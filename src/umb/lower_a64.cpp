// Lowers the pipeline IR to one fused AArch64 loop. The strategies differ in how a Filter is lowered.
//
// Register plan. Generated code is a leaf function.
//   x0       morsel, then scratch once its fields are loaded
//   x1       frame
//   x2, x3   current row, end row; positions in the selection vector if there is one
//   x4-x11   fixed for the whole loop: column addresses, accumulators, array addresses, constants
//   x12-x17  temporaries, each freed at the last use of its value
//   x19-x28  more of either. Which of them are used is known only after the loop is emitted, so the
//            entry that saves them comes last and jumps to the front. Most queries need none.
// x18 belongs to the platform on macOS.
#include <asmjit/a64.h>
#include <asmjit/core.h>

#include <algorithm>
#include <bit>
#include <cstdlib>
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
      : fn_(fn), strategy_(canRun(strategy, fn)), a_(a), slots_(fn.insts().size(), Slot{}, arena), filters_(arena) {
    for (uint32_t i = 0; i < slots_.size(); ++i) slots_[i].usesLeft = fn.insts()[i].uses;
  }

  /// Emits the function and returns its entry point.
  asmjit::Label run() {
    const auto insts = fn_.insts();
    const asmjit::Label body = a_.new_label(), loop = a_.new_label(), done = a_.new_label(), exit = a_.new_label();
    a_.bind(body);
    if (std::ranges::any_of(insts, hasEffect)) {
      if (strategy_ == Strategy::VectorFilter) pushDownFilter();
      emitSetup();
      a_.cmp(cursor_, end_);
      a_.b_hs(done);

      a_.bind(loop);
      if (selects()) {
        row_ = x(allocTemp());
        a_.ldrh(row_.w(), a64::ptr(x(selection_), cursor_, a64::lsl(1)));
      }
      for (uint32_t i = 0; i < insts.size(); ++i) emitRoot(i);
      a_.bind(nextRow_);
      a_.add(cursor_, cursor_, 1);
      a_.cmp(cursor_, end_);
      a_.b_lo(loop);

      for (uint32_t i = 0; i < insts.size(); ++i)
        if (inRegister(insts[i])) flush(insts[i], x(slots_[i].fixed));
        else if (insts[i].op == Op::Insert) a_.str(x(slots_[i].fixed), cursorField(insts[i]));
    }
    a_.bind(done);
    a_.mov(a64::w0, static_cast<uint32_t>(Status::Ok));
    a_.bind(exit);
    const uint32_t saved = usedRegs_ & kCalleeSaved;
    forEachSaved(saved, [&](const Gp& l, const Gp& r, int32_t at) { a_.ldp(l, r, a64::ptr(a64::sp, at)); });
    if (saved) a_.add(a64::sp, a64::sp, frameBytes(saved));
    a_.ret(a64::x30);
    if (overflowUsed_) {
      a_.bind(overflow_);
      a_.mov(a64::w0, static_cast<uint32_t>(Status::Overflow));
      a_.b(exit);
    }
    asmjit::Label entry = body;
    if (saved) {
      a_.bind(entry = a_.new_label());
      a_.sub(a64::sp, a64::sp, frameBytes(saved));
      forEachSaved(saved, [&](const Gp& l, const Gp& r, int32_t at) { a_.stp(l, r, a64::ptr(a64::sp, at)); });
      a_.b(body);
    }
    if (mapsUsed_) {
      codeBytes_ = a_.offset();
      a_.bind(maps_);
      a_.embed(fn_.mapBytes().data(), fn_.mapBytes().size());
    }
    return entry;
  }

  /// Size of the instructions if data follows them, else 0.
  size_t codeBytes() const { return codeBytes_; }

  /// Predicates left to the runtime.
  std::span<const ColumnFilter> filters() const { return filters_; }

private:
  static constexpr uint8_t kNone = 0xff;
  static constexpr uint32_t kFixedFirst = 0xffu << 4;    // x4-x11
  static constexpr uint32_t kTempFirst = 0x3fu << 12;     // x12-x17
  static constexpr uint32_t kCalleeSaved = 0x3ffu << 19;  // x19-x28
  static constexpr uint32_t kForever = UINT32_MAX; // more uses than any pipeline has

  struct Slot {
    uint32_t usesLeft = 0;
    uint8_t reg = kNone;   // holds the value
    uint8_t fixed = kNone; // Load, Byte: column address; Element: array address; Sum, Count: accumulator or the
                           // worker's array of them; Insert: end of the entries; Lookup: directory; At: first
                           // entry; Map: its bytes
    uint8_t extra = kNone; // Lookup: shift; Byte: start of the text; RowId: number of the vector's first row
  };

  static Gp x(uint8_t id) { return a64::x(id); }
  static Gp w(uint8_t id) { return a64::w(id); }
  static bool is32(Range r) { return r.hi <= UINT32_MAX; }
  static bool isAccumulator(const Inst& i) { return i.op == Op::Sum || i.op == Op::Count; }
  /// Adding zero undoes a sum, but nothing undoes a lookup or an insert, so with those rejected rows
  /// have to branch.
  static Strategy canRun(Strategy s, const ir::Function& fn) {
    return s == Strategy::Branchless && !fn.tables().empty() ? Strategy::MergedBranch : s;
  }
  static bool hasEffect(const Inst& i) { return i.op >= Op::Insert; }
  static a64::Mem cursorField(const Inst& insert) {
    return a64::ptr(a64::x1, static_cast<int32_t>(insert.b + offsetof(HashTableAccess, cursor)));
  }
  static bool inRegister(const Inst& i) { return isAccumulator(i) && i.b == ir::kFrame; }
  /// Whether other workers may add to the same field, if the worker has no array for it. A new entry belongs to
  /// the worker that inserts it, but one that a lookup finds is shared.
  bool isShared(const Inst& i) const {
    return isAccumulator(i) && i.b != ir::kFrame && (fn_[{i.b}].op == Op::Lookup || fn_[{i.b}].op == Op::At);
  }
  bool selects() const { return !filters_.empty() || fn_.text(); }

  uint8_t alloc(uint32_t preferred) {
    const uint32_t free = freeRegs_ & preferred ? freeRegs_ & preferred : freeRegs_ & kCalleeSaved;
    if (!free) throw CompileError("pipeline needs more registers than there are");
    const auto id = static_cast<uint8_t>(std::countr_zero(free));
    freeRegs_ &= ~(1u << id);
    usedRegs_ |= 1u << id;
    return id;
  }
  uint8_t allocFixed() { return alloc(kFixedFirst); }
  uint8_t allocTemp() { return alloc(kTempFirst); }
  void freeTemp(uint8_t id) { freeRegs_ |= 1u << id; }

  static uint32_t frameBytes(uint32_t saved) { return static_cast<uint32_t>(std::popcount(saved) + 1) / 2 * 16; }
  /// Calls f(left, right, offset) for the saved registers in pairs; xzr fills an odd one up.
  template <class F>
  static void forEachSaved(uint32_t saved, F&& f) {
    const auto lowest = [](uint32_t set) -> Gp { return set ? x(static_cast<uint8_t>(std::countr_zero(set))) : a64::xzr; };
    int32_t at = 0;
    while (saved) {
      const uint32_t rest = saved & (saved - 1);
      f(lowest(saved), lowest(rest), at);
      saved = rest & (rest - 1);
      at += 16;
    }
  }

  /// Loads everything that stays the same during the loop.
  void emitSetup() {
    const auto insts = fn_.insts();
    uint8_t base = kNone;
    if (selects()) {
      selection_ = allocFixed();
      base = allocTemp();
      a_.ldp(x(selection_), x(base), a64::ptr(morsel_, offsetof(Morsel, selection)));
    }
    a_.ldp(cursor_, end_, a64::ptr(morsel_, offsetof(Morsel, begin)));
    if (!fn_.ownSums().empty()) {
      const uint8_t arrays = allocTemp();
      a_.ldr(x(arrays), a64::ptr(morsel_, offsetof(Morsel, own)));
      int32_t at = 0;
      for (uint32_t i = 0; i < insts.size(); ++i) {
        if (!fn_.isOwnSum(insts[i])) continue;
        a_.ldr(x(slots_[i].fixed = allocFixed()), a64::ptr(x(arrays), at));
        at += sizeof(void*);
      }
      freeTemp(arrays);
    }
    a_.ldr(morsel_, a64::ptr(morsel_, offsetof(Morsel, columns)));
    for (uint32_t i = 0; i < insts.size(); ++i)
      if (slots_[i].usesLeft && (immediateOperand(insts[i]) || shiftOperand(insts[i]))) --slots_[insts[i].b].usesLeft;
    for (uint32_t i = 0; i < insts.size(); ++i) {
      const Inst& inst = insts[i];
      Slot& s = slots_[i];
      if (inRegister(inst)) {
        s.fixed = allocFixed();
        a_.mov(x(s.fixed), 0);
      } else if (inst.op == Op::Insert) {
        s.fixed = allocFixed();
        a_.ldr(x(s.fixed), cursorField(inst));
      } else if (inst.op == Op::Lookup) {
        if (hashFactor_ == kNone) {
          a_.mov(x(hashFactor_ = allocFixed()), HashTableBase::kHashFactor);
          a_.mov(x(tags_ = allocFixed()), reinterpret_cast<uint64_t>(kBloomTags.data()));
        }
        s.fixed = allocFixed();
        s.extra = allocFixed();
        static_assert(offsetof(HashTableAccess, shift) == offsetof(HashTableAccess, directory) + 8);
        a_.ldp(x(s.fixed), x(s.extra), a64::ptr(frame_, static_cast<int32_t>(inst.b + offsetof(HashTableAccess, directory))));
      }
      if (!s.usesLeft) continue;
      switch (inst.op) {
      case Op::At:
        if (inst.bytes) break;
        s.fixed = allocFixed();
        a_.ldr(x(s.fixed), a64::ptr(frame_, static_cast<int32_t>(inst.b + offsetof(DenseAccess, entries))));
        break;
      case Op::Map: {
        mapsUsed_ = true;
        s.fixed = allocFixed();
        a_.adr(x(s.fixed), maps_);
        const auto bias = static_cast<int64_t>(inst.b) - static_cast<int64_t>(fn_.range({inst.a}).lo);
        if (bias) withImmediate(static_cast<uint64_t>(std::abs(bias)), [&](const auto& by) {
          if (bias > 0) a_.add(x(s.fixed), x(s.fixed), by.x);
          else a_.sub(x(s.fixed), x(s.fixed), by.x);
        });
        break;
      }
      case Op::RowId:
        if (!selects()) break;
        s.extra = allocFixed();
        a_.mov(x(s.extra), x(base));
        break;
      case Op::Byte:
        s.fixed = allocFixed();
        s.extra = allocFixed();
        a_.ldr(x(s.extra), a64::ptr(morsel_, static_cast<int32_t>(inst.a * sizeof(void*))));
        if (selects()) a_.add(x(s.fixed), x(s.extra), x(base), a64::lsl(2));
        else a_.mov(x(s.fixed), x(s.extra));
        break;
      case Op::Load:
        s.fixed = allocFixed();
        a_.ldr(x(s.fixed), a64::ptr(morsel_, static_cast<int32_t>(inst.a * sizeof(void*))));
        if (selects()) a_.add(x(s.fixed), x(s.fixed), x(base), a64::lsl(std::countr_zero(elementBytes(inst))));
        break;
      case Op::Element: {
        s.fixed = allocFixed();
        const auto offset = static_cast<int64_t>(static_cast<int32_t>(inst.b));
        a_.mov(x(s.fixed), offset);
        a_.add(x(s.fixed), x(s.fixed), frame_);
        break;
      }
      default: break;
      }
    }
    if (base != kNone) freeTemp(base);
    for (uint32_t i = 0; i < insts.size(); ++i) {
      Slot& s = slots_[i];
      if (insts[i].op != Op::Const || !s.usesLeft) continue;
      if (std::popcount(freeRegs_ & (kFixedFirst | kCalleeSaved)) <= 4) break; // every row computes the others again
      s.reg = allocFixed();
      s.usesLeft = kForever;
      a_.mov(x(s.reg), fn_.range({i}).lo);
    }
  }

  /// Distance between the values of a column. An 8-byte load reads half of a string.
  static unsigned elementBytes(const Inst& load) { return load.bytes == 8 ? sizeof(ShortString) : load.bytes; }

  /// Additions take constants up to 24 bits without a register.
  bool immediateOperand(const Inst& add) const {
    if (add.op != Op::Add) return false;
    const Range r = fn_.range({add.b});
    return r.isPoint() && a64::Utils::is_add_sub_imm(r.lo);
  }
  /// Multiplications by a power of two are shifts.
  bool shiftOperand(const Inst& mul) const {
    if (mul.op != Op::Mul) return false;
    const Range r = fn_.range({mul.b});
    return r.isPoint() && std::has_single_bit(r.lo);
  }

  /// Register of a value, computed at its first use.
  uint8_t get(ValueId v) {
    Slot& s = slots_[v.index];
    if (s.reg != kNone) return s.reg;
    const Inst& i = fn_[v];
    switch (i.op) {
    case Op::Load:
      s.reg = allocTemp();
      switch (i.bytes) {
      case 1: a_.ldrb(w(s.reg), a64::ptr(x(s.fixed), row_)); break;
      case 2: a_.ldrh(w(s.reg), a64::ptr(x(s.fixed), row_, a64::lsl(1))); break;
      case 4: a_.ldr(w(s.reg), a64::ptr(x(s.fixed), row_, a64::lsl(2))); break;
      case 8:
        a_.add(x(s.reg), x(s.fixed), row_, a64::lsl(4));
        a_.ldr(x(s.reg), a64::ptr(x(s.reg), unsigned{i.offset}));
        break;
      default: throw CompileError("unsupported column width");
      }
      break;
    case Op::Const:
      s.reg = allocTemp();
      a_.mov(x(s.reg), fn_.range(v).lo);
      break;
    case Op::Byte:
      s.reg = allocTemp();
      a_.ldr(w(s.reg), a64::ptr(x(s.fixed), row_, a64::lsl(2)));
      if (i.offset) a_.add(x(s.reg), x(s.reg), unsigned{i.offset});
      a_.ldrb(w(s.reg), a64::ptr(x(s.extra), x(s.reg)));
      break;
    case Op::RowId:
      s.reg = allocTemp();
      if (selects()) a_.add(x(s.reg), row_, x(s.extra));
      else a_.mov(x(s.reg), row_);
      break;
    case Op::Map: {
      const uint8_t at = get({i.a});
      done({i.a});
      s.reg = allocTemp();
      a_.ldrb(w(s.reg), a64::ptr(x(s.fixed), x(at)));
      break;
    }
    case Op::Add:
    case Op::Sub:
    case Op::Mul: {
      if (immediateOperand(i) || shiftOperand(i)) {
        const uint8_t l = get({i.a});
        done({i.a});
        s.reg = allocTemp(); // may reuse the operand's register
        const uint64_t r = fn_.range({i.b}).lo;
        if (i.op == Op::Add) a_.add(x(s.reg), x(l), r);
        else a_.lsl(x(s.reg), x(l), std::countr_zero(r));
        break;
      }
      const ValueId l{i.a}, r{i.b};
      const uint8_t rl = get(l), rr = get(r);
      done(l);
      done(r);
      s.reg = allocTemp(); // may reuse an operand's register
      if (i.op == Op::Add) a_.add(x(s.reg), x(rl), x(rr));
      else if (i.op == Op::Sub) a_.sub(x(s.reg), x(rl), x(rr));
      else if (is32(fn_.range(l)) && is32(fn_.range(r))) a_.umull(x(s.reg), w(rl), w(rr));
      else a_.mul(x(s.reg), x(rl), x(rr));
      break;
    }
    case Op::Element: {
      const uint8_t index = get({i.a});
      done({i.a});
      s.reg = allocTemp();
      if (std::has_single_bit(unsigned{i.offset})) {
        a_.add(x(s.reg), x(s.fixed), x(index), a64::lsl(std::countr_zero(unsigned{i.offset})));
      } else {
        const uint8_t stride = allocTemp();
        a_.mov(x(stride), unsigned{i.offset});
        a_.madd(x(s.reg), x(index), x(stride), x(s.fixed));
        freeTemp(stride);
      }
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
    Slot& s = slots_[index];
    if (i.op == Op::Lookup) {
      s.reg = emitLookup(i, s);
      if (!s.usesLeft) freeTemp(std::exchange(s.reg, kNone));
    } else if (i.op == Op::At) {
      emitAt(i, s);
    } else if (i.op == Op::Field) {
      if (s.usesLeft) emitField(i, s);
    } else if (i.op == Op::Min || i.op == Op::Max) {
      emitExtreme(i);
    } else if (i.op == Op::Insert) {
      s.reg = allocTemp();
      a_.mov(x(s.reg), x(s.fixed));
      a_.add(x(s.fixed), x(s.fixed), unsigned{i.offset});
      clear(x(s.reg), offsetof(EntryHeader, key) + i.bytes, i.offset);
      if (!s.usesLeft) freeTemp(std::exchange(s.reg, kNone));
    } else if (i.op == Op::Store) {
      const uint8_t v = get({i.a});
      const auto field = a64::ptr(x(get({i.b})), unsigned{i.offset});
      switch (i.bytes) {
      case 1: a_.strb(w(v), field); break;
      case 2: a_.strh(w(v), field); break;
      case 4: a_.str(w(v), field); break;
      case 8: a_.str(x(v), field); break;
      default: throw CompileError("unsupported field width");
      }
      done({i.a});
      done({i.b});
    } else if (i.op == Op::Filter) {
      if (strategy_ == Strategy::ShortCircuit) {
        for (ValueId p : fn_.operands(i)) a_.b(asmjit::arm::negate_cond(compare(test(p))), nextRow_);
      } else {
        mergeFilter(fn_.operands(i));
      }
    } else if (inRegister(i)) {
      accumulate(i, x(s.fixed));
    } else if (fn_.isOwnSum(i)) {
      accumulateOwn(i, x(s.fixed));
    } else if (isShared(i)) {
      accumulateShared(i);
    } else if (isAccumulator(i)) {
      const uint8_t address = get({i.b});
      const auto field = a64::ptr(x(address), unsigned{i.offset});
      prepare(i); // so that the field is read as late as possible
      const uint8_t t = allocTemp();
      a_.ldr(x(t), field);
      accumulate(i, x(t));
      a_.str(x(t), field);
      freeTemp(t);
      done({i.b});
    }
    // Everything else is a value and is computed on demand.
  }

  /// Zeroes the bytes [from, to) behind an address, both multiples of four.
  void clear(const Gp& address, uint32_t from, uint32_t to) {
    while (from < to) {
      const auto at = a64::ptr(address, from);
      if (from % 8 || to - from < 8) a_.str(a64::wzr, at), from += 4;
      else if (to - from < 16 || from > 504) a_.str(a64::xzr, at), from += 8; // the reach of stp
      else a_.stp(a64::xzr, a64::xzr, at), from += 16;
    }
  }

  void emitAt(const Inst& i, Slot& s) {
    const uint8_t key = get({i.a});
    const uint8_t t = allocTemp();
    a_.ldr(x(t), a64::ptr(frame_, static_cast<int32_t>(i.b + offsetof(DenseAccess, count))));
    a_.cmp(x(key), x(t));
    a_.b_hs(nextRow_);
    if (s.usesLeft) {
      s.reg = t;
      if (i.bytes) a_.mov(x(t), x(key));
      else entryAddress(x(t), x(s.fixed), x(key), i.offset);
    } else {
      freeTemp(t);
    }
    done({i.a});
  }

  /// `to` may not be one of the other two.
  void entryAddress(const Gp& to, const Gp& entries, const Gp& key, unsigned stride) {
    if (std::has_single_bit(stride)) {
      a_.add(to, entries, key, a64::lsl(std::countr_zero(stride)));
    } else {
      a_.mov(to, stride);
      a_.madd(to, key, to, entries);
    }
  }

  void emitField(const Inst& i, Slot& s) {
    const auto field = a64::ptr(x(get({i.a})), unsigned{i.offset});
    s.reg = allocTemp();
    switch (i.bytes) {
    case 1: a_.ldrb(w(s.reg), field); break;
    case 2: a_.ldrh(w(s.reg), field); break;
    case 4: a_.ldr(w(s.reg), field); break;
    case 8: a_.ldr(x(s.reg), field); break;
    default: throw CompileError("unsupported field width");
    }
    done({i.a});
  }

  /// One atomic instruction, because other workers may change the field as well.
  void emitExtreme(const Inst& i) {
    needAtomics();
    const uint8_t v = get({i.a});
    const uint8_t field = allocTemp();
    a_.add(x(field), x(get({i.b})), unsigned{i.offset});
    const Gp value = i.bytes == 8 ? x(v) : w(v);
    if (i.op == Op::Min) a_.stumin(value, a64::ptr(x(field)));
    else a_.stumax(value, a64::ptr(x(field)));
    freeTemp(field);
    done({i.a});
    done({i.b});
  }

  void needAtomics() const {
    if (!a_.code()->cpu_features().arm().has_lse()) throw CompileError("joins need a CPU with LSE atomics (Armv8.1)");
  }

  /// The same steps as HashTableBase::find. Returns the register with the entry's address.
  uint8_t emitLookup(const Inst& i, const Slot& table) {
    const uint8_t key = get({i.a});
    const uint8_t entry = allocTemp(), t = allocTemp();
    const asmjit::Label chain = a_.new_label(), found = a_.new_label();
    a_.mul(x(entry), x(key), x(hashFactor_));
    a_.ubfx(x(t), x(entry), HashTableBase::kTagShift, HashTableBase::kTagBits);
    a_.ldrh(w(t), a64::ptr(x(tags_), x(t), a64::lsl(1)));
    a_.lsr(x(entry), x(entry), x(table.extra));
    a_.ldr(x(entry), a64::ptr(x(table.fixed), x(entry), a64::lsl(3)));
    a_.bics(a64::xzr, x(t), x(entry)); // tag bits that the slot lacks
    a_.b_ne(nextRow_);
    a_.lsr(x(entry), x(entry), 16);
    a_.bind(chain);
    const auto sized = [&](uint8_t id) { return i.bytes == 8 ? x(id) : w(id); };
    a_.ldr(sized(t), a64::ptr(x(entry), offsetof(EntryHeader, key)));
    a_.cmp(sized(t), sized(key));
    a_.b_eq(found);
    a_.ldr(x(entry), a64::ptr(x(entry), offsetof(EntryHeader, next)));
    a_.cbnz(x(entry), chain);
    a_.b(nextRow_);
    a_.bind(found);
    freeTemp(t);
    done({i.a});
    return entry;
  }

  /// Moves predicates on plain columns out of the first filter, unless an accumulator comes before it.
  void pushDownFilter() {
    const auto insts = fn_.insts();
    const auto root = std::ranges::find_if(insts, [](const Inst& i) { return i.op >= Op::Filter; });
    if (root->op != Op::Filter) return;
    for (ValueId p : fn_.operands(*root)) {
      const Inst& load = insts[fn_[p].a];
      if (fn_[p].op != Op::InRange || load.op != Op::Load || load.bytes > 4 || filters_.size() == PipelineCode::kMaxFilters) continue;
      const Range want = fn_.interval(fn_[p]);
      filters_.push_back({load.a, load.bytes, static_cast<uint32_t>(want.lo), static_cast<uint32_t>(want.hi - want.lo)});
      // Every selected row passes, so later filters need not test it either.
      slots_[fn_[p].a].usesLeft -= std::exchange(slots_[p.index].usesLeft, 0);
    }
  }

  /// A predicate reduced to one unsigned comparison of `reg` with `imm`: at most, at least or equal.
  struct Test {
    uint8_t reg;
    bool narrow;
    CondCode passes; // LS, HS or EQ, and for two values also LO or NE
    uint64_t imm;
    std::optional<ValueId> value; // held by `reg`; if empty, `reg` is a temporary of the test
    std::optional<ValueId> other = {}; // compared with instead of `imm`
  };

  /// Computes the operand of a predicate's comparison, to be passed on to `compare` or `compareIf`.
  Test test(ValueId predicate) {
    const Inst& p = fn_[predicate];
    const ValueId v{p.a};
    if (p.op == Op::Compare) {
      --slots_[predicate.index].usesLeft;
      constexpr CondCode kPasses[]{CondCode::kLO, CondCode::kLS, CondCode::kEQ, CondCode::kNE}; // by Relation
      const ValueId other{p.b};
      get(other);
      return {get(v), is32(fn_.range(v)) && is32(fn_.range(other)), kPasses[p.bytes], 0, v, other};
    }
    if (p.op != Op::InRange) throw CompileError("filter operand is not a predicate");
    const Range known = fn_.range(v), want = fn_.interval(p);
    const bool narrow = is32(known);
    --slots_[predicate.index].usesLeft;
    const uint8_t r = get(v);
    if (want.isPoint()) return {r, narrow, CondCode::kEQ, want.lo, v};
    if (want.lo == known.lo) return {r, narrow, CondCode::kLS, want.hi, v};
    if (want.hi == known.hi) return {r, narrow, CondCode::kHS, want.lo, v};
    // lo <= v <= hi  <=>  v - lo <= hi - lo, unsigned
    const uint8_t t = allocTemp();
    withImmediate(want.lo, [&](const auto& lo) {
      if (narrow) a_.sub(w(t), w(r), lo.w);
      else a_.sub(x(t), x(r), lo.x);
    });
    done(v);
    return {t, narrow, CondCode::kLS, want.hi - want.lo, std::nullopt};
  }

  void release(const Test& t) {
    if (t.other) done(*t.other);
    if (t.value) done(*t.value);
    else freeTemp(t.reg);
  }

  CondCode compare(const Test& t) {
    if (t.other) {
      if (t.narrow) a_.cmp(w(t.reg), w(get(*t.other)));
      else a_.cmp(x(t.reg), x(get(*t.other)));
    } else {
      withImmediate(t.imm, [&](const auto& i) {
        if (t.narrow) a_.cmp(w(t.reg), i.w);
        else a_.cmp(x(t.reg), i.x);
      });
    }
    release(t);
    return t.passes;
  }

  /// Compares if `condition` holds, else sets the flags so that the test fails.
  CondCode compareIf(CondCode condition, const Test& t) {
    // NZCV. Carry set means higher or same, zero set means equal. All flags clear means lower and not equal.
    const uint32_t failed = t.passes == CondCode::kLS || t.passes == CondCode::kLO ? 0b0010 : t.passes == CondCode::kNE ? 0b0100 : 0;
    if (t.other) {
      if (t.narrow) a_.ccmp(w(t.reg), w(get(*t.other)), failed, condition);
      else a_.ccmp(x(t.reg), x(get(*t.other)), failed, condition);
    } else if (t.imm < 32) {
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
    return t.passes;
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
    if (p.op != Op::InRange) return 0;
    const Range known = fn_.range({p.a}), want = fn_.interval(p);
    return want.isPoint() ? want.lo : want.lo == known.lo ? want.hi : want.hi == known.hi ? want.lo : want.hi - want.lo;
  }

  /// Whether a sum adds a product that nothing else needs, so that one instruction can do both.
  bool fusesProduct(const Inst& i) const {
    if (i.op != Op::Sum || i.checked) return false;
    const Inst& v = fn_[{i.a}];
    const Slot& s = slots_[i.a];
    return v.op == Op::Mul && !shiftOperand(v) && s.reg == kNone && s.usesLeft == 1 && is32(fn_.range({v.a})) && is32(fn_.range({v.b}));
  }

  /// Computes the operands of an accumulator.
  void prepare(const Inst& i) {
    if (i.op != Op::Sum) return;
    if (fusesProduct(i)) {
      get({fn_[{i.a}].a});
      get({fn_[{i.a}].b});
    } else {
      get({i.a});
    }
  }

  void accumulate(const Inst& i, const Gp& acc) {
    if (i.op == Op::Count) {
      // The register of a field of the frame starts at zero, so a count fits. `flush` checks the field.
      const bool checked = i.checked && !inRegister(i);
      if (mask_ == kNone) {
        add(acc, acc, 1, checked);
      } else if (!checked) {
        a_.sub(acc, acc, x(mask_)); // the mask of a matching row is -1
      } else {
        const uint8_t one = allocTemp();
        a_.neg(x(one), x(mask_));
        add(acc, acc, x(one), true);
        freeTemp(one);
      }
    } else if (fusesProduct(i)) {
      const Inst& product = fn_[{i.a}];
      const uint8_t l = get({product.a}), r = get({product.b});
      withMask(l, [&](uint8_t masked) { a_.umaddl(acc, w(masked), w(r), acc); });
      done({product.a});
      done({product.b});
    } else {
      withMask(get({i.a}), [&](uint8_t masked) { add(acc, acc, x(masked), i.checked); });
      done({i.a});
    }
  }

  /// Adds to the worker's array, in which the entry's key is the index.
  void accumulateOwn(const Inst& i, const Gp& array) {
    const uint8_t key = get({i.b});
    prepare(i);
    const uint8_t t = allocTemp();
    if (i.op == Op::Sum) {
      const auto sum = a64::ptr(array, x(key), a64::lsl(3));
      a_.ldr(x(t), sum);
      accumulate(i, x(t));
      a_.str(x(t), sum);
    } else {
      needAtomics();
      const asmjit::Label counted = a_.new_label();
      const auto count = a64::ptr(array, x(key));
      a_.ldrb(w(t), count);
      a_.add(w(t), w(t), 1);
      a_.strb(w(t), count);
      a_.tbz(w(t), 8, counted);
      // The byte is zero again, and t holds what has to be added to the entry instead.
      const Inst& at = fn_[{i.b}];
      const uint8_t entries = allocTemp(), field = allocTemp();
      a_.ldr(x(entries), a64::ptr(frame_, static_cast<int32_t>(at.b + offsetof(DenseAccess, entries))));
      entryAddress(x(field), x(entries), x(key), at.offset);
      a_.add(x(field), x(field), unsigned{i.offset});
      addAtomic(x(field), x(t), i.checked);
      freeTemp(field);
      freeTemp(entries);
      a_.bind(counted);
    }
    freeTemp(t);
    done({i.b});
  }

  /// Adds with one atomic instruction. Pipelines with a lookup are never branchless, so there is no mask.
  void accumulateShared(const Inst& i) {
    needAtomics();
    const uint8_t v = i.op == Op::Sum ? get({i.a}) : allocTemp();
    if (i.op == Op::Count) a_.mov(x(v), 1);
    const uint8_t field = allocTemp();
    a_.add(x(field), x(get({i.b})), unsigned{i.offset});
    addAtomic(x(field), x(v), i.checked);
    freeTemp(field);
    if (i.op == Op::Sum) done({i.a});
    else freeTemp(v);
    done({i.b});
  }

  void addAtomic(const Gp& field, const Gp& v, bool checked) {
    if (!checked) {
      a_.stadd(v, a64::ptr(field));
      return;
    }
    const uint8_t old = allocTemp();
    a_.ldadd(v, x(old), a64::ptr(field));
    add(x(old), x(old), v, true);
    freeTemp(old);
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
    const auto field = a64::ptr(frame_, unsigned{i.offset});
    a_.ldr(morsel_, field);
    add(morsel_, morsel_, acc, i.checked);
    a_.str(morsel_, field);
  }

  void add(const Gp& d, const Gp& l, const auto& r, bool checked) { // `r` is a register or a small constant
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
  const Gp morsel_ = a64::x0, frame_ = a64::x1, cursor_ = a64::x2, end_ = a64::x3;
  Gp row_ = cursor_; // VectorFilter: a temporary with the selected row
  const asmjit::Label nextRow_ = a_.new_label();
  asmjit::Label overflow_;
  bool overflowUsed_ = false;
  uint8_t mask_ = kNone; // Branchless: all ones if the current row passed the filters, else zero
  uint8_t selection_ = kNone;
  uint8_t hashFactor_ = kNone, tags_ = kNone; // set if there is a lookup
  const asmjit::Label maps_ = a_.new_label();
  bool mapsUsed_ = false;
  size_t codeBytes_ = 0;
  uint32_t freeRegs_ = kFixedFirst | kTempFirst | kCalleeSaved, usedRegs_ = 0;
};

} // namespace

struct Compiler::Backend {
  asmjit::JitRuntime runtime;
  asmjit::CodeHolder code;
  FirstError errors;
  a64::Assembler assembler;
  size_t entry = 0, codeBytes = 0; // of the last function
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
  const asmjit::Label entry = lowering.run();
  b.errors.rethrow();
  PipelineCode result;
  result.filterCount = static_cast<uint32_t>(lowering.filters().size());
  std::ranges::copy(lowering.filters(), result.filters.begin());
  result.text = fn.text();
  if (result.text) result.columns |= 1u << result.text->column;
  for (const Inst& i : fn.insts())
    if (i.op == Op::Load || i.op == Op::Byte) result.columns |= 1u << i.a;
  if (fn.tables().size() > PipelineCode::kMaxTables) throw CompileError("pipeline uses too many hash tables");
  result.tableCount = static_cast<uint32_t>(fn.tables().size());
  std::ranges::copy(fn.tables(), result.tables.begin());
  if (fn.ownSums().size() > PipelineCode::kMaxOwnSums) throw CompileError("pipeline has too many sums of its own");
  result.ownSumCount = static_cast<uint32_t>(fn.ownSums().size());
  std::ranges::copy(fn.ownSums(), result.ownSums.begin());
  if (fn.merges().size() > PipelineCode::kMaxMerges) throw CompileError("aggregates of the pipeline are too scattered");
  result.mergeCount = static_cast<uint32_t>(fn.merges().size());
  std::ranges::copy(fn.merges(), result.merges.begin());
  result.frameBytes = fn.frameBytes();
  // Copies the code into MAP_JIT memory, toggling write permission and flushing the instruction cache.
  if (const auto err = b.runtime.add(&result.memory, &b.code); err != asmjit::Error::kOk)
    throw CompileError(std::format("asmjit: cannot publish code, error {}", static_cast<unsigned>(err)));
  b.entry = b.code.label_offset(entry);
  b.codeBytes = lowering.codeBytes() ? lowering.codeBytes() : b.code.text_section()->buffer().size();
  result.fn = reinterpret_cast<PipelineFn>(static_cast<std::byte*>(result.memory) + b.entry);
  return result;
}

void Compiler::release(const PipelineCode& code) noexcept { backend_->runtime.release(code.memory); }

size_t Compiler::lastEntry() const { return backend_->entry / sizeof(uint32_t); }

std::span<const uint32_t> Compiler::lastCode() const {
  const auto& text = backend_->code.text_section()->buffer();
  return {reinterpret_cast<const uint32_t*>(text.data()), backend_->codeBytes / sizeof(uint32_t)};
}

} // namespace umb
