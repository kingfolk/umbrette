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
#include "umb/emitter_a64.h"
#include "umb/row_store.h"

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
  void handle_error(asmjit::Error error, const char* message, asmjit::BaseEmitter*) override {
    if (error_ != asmjit::Error::kOk) return;
    error_ = error;
    message_ = message ? message : ""; // asmjit can be built without texts
  }
  void rethrow() const {
    if (error_ != asmjit::Error::kOk) throw CompileError(std::format("asmjit: error {} {}", static_cast<unsigned>(error_), message_));
  }
  void clear() { error_ = asmjit::Error::kOk; }

private:
  asmjit::Error error_ = asmjit::Error::kOk;
  std::string message_;
};

class Lowering {
public:
  Lowering(const ir::Function& fn, Strategy strategy, Emitter& a, std::pmr::memory_resource* arena)
      : fn_(fn), strategy_(canRun(strategy, fn)), a_(a), slots_(fn.insts().size(), Slot{}, arena), filters_(arena), bounds_(arena), guards_(arena) {
    Slot* s = slots_.data();
    for (const Inst& i : fn.insts()) {
      s++->usesLeft = i.uses;
      used_ |= bitOf(i.op);
    }
    setsFlags_ = uses({Op::Bit, Op::Float, Op::AddChecked, Op::SubChecked, Op::MulChecked, Op::Narrow});
  }

  /// Emits the function and returns its entry point.
  asmjit::Label run() {
    const auto insts = fn_.insts();
    const asmjit::Label body = a_.new_label(), loop = a_.new_label(), done = a_.new_label(), exit = a_.new_label();
    a_.bind(body);
    if (used_ >= bitOf(Op::Insert)) { // it has an effect
      liftGuards();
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
      if (skip_.id() != nextRow_.id()) a_.b(skip_); // the next match of the innermost join
      a_.bind(nextRow_);
      a_.add(cursor_, cursor_, 1);
      a_.cmp(cursor_, end_);
      a_.b_lo(loop);

      for (uint32_t i = 0; i < insts.size(); ++i)
        if (slots_[i].fixed == kNone) continue; // it is in the frame already
        else if (inRegister(insts[i])) flush(insts[i], x(slots_[i].fixed));
        else if (insts[i].op == Op::Insert || insts[i].op == Op::Append) a_.str(x(slots_[i].fixed), cursorField(insts[i]));
    }
    a_.bind(done);
    a_.mov(a64::w0, static_cast<uint32_t>(Status::Ok));
    a_.bind(exit);
    const uint32_t saved = usedRegs_ & kCalleeSaved, spilled = (spilled_ + 1) / 2 * 16;
    forEachSaved(saved, [&](const Gp& l, const Gp& r, int32_t at) { a_.ldp(l, r, a64::ptr(a64::sp, static_cast<int32_t>(spilled) + at)); });
    if (saved || spilled) a_.add(a64::sp, a64::sp, spilled + frameBytes(saved));
    a_.ret(a64::x30);
    if (overflowUsed_) {
      a_.bind(overflow_);
      a_.mov(a64::w0, static_cast<uint32_t>(Status::Overflow));
      a_.b(exit);
    }
    if (repeatedUsed_) {
      a_.bind(repeated_);
      a_.mov(a64::w0, static_cast<uint32_t>(Status::Repeated));
      a_.b(exit);
    }
    for (const Growth& g : growths_) emitGrowth(g, exit);
    asmjit::Label entry = body;
    if (saved || spilled) {
      a_.bind(entry = a_.new_label());
      a_.sub(a64::sp, a64::sp, spilled + frameBytes(saved));
      forEachSaved(saved, [&](const Gp& l, const Gp& r, int32_t at) { a_.stp(l, r, a64::ptr(a64::sp, static_cast<int32_t>(spilled) + at)); });
      a_.b(body);
    }
    if (maps_.is_valid()) {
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
  std::span<const BoundFilter> bounds() const { return bounds_; }
  std::span<const Guard> guards() const { return guards_; }

private:
  static constexpr uint8_t kNone = 0xff;
  static constexpr uint32_t kFixedFirst = 0xffu << 4;    // x4-x11
  static constexpr uint32_t kTempFirst = 0x3fu << 12;     // x12-x17
  static constexpr uint32_t kCalleeSaved = 0x3ffu << 19;  // x19-x28
  static constexpr uint32_t kForever = UINT32_MAX / 2; // more uses than any pipeline has
  static constexpr int kLeftFree = 8; // registers that are not fixed if there is another way

  struct Slot {
    uint32_t usesLeft = 0;
    uint8_t reg = kNone;   // holds the value
    uint8_t fixed = kNone; // Load, Byte: column address; Element: array address; Sum, Count: accumulator or the
                           // worker's array of them; Insert, Append: end of the entries; Lookup, Upsert: directory;
                           // At: first entry; Map: its bytes. Without one, each use computes it
    uint8_t extra = kNone; // Lookup, Upsert: shift; Byte: start of the text; RowId: number of the vector's first row
    bool held = false;     // somebody is about to use the register
    bool kept = false;     // the register holds the value until the end, because a loop over matches needs it again
    uint16_t spill = 0;    // if not zero, the value is also on the stack, in the 8 bytes with this number, from one
    uint32_t touched = 0;  // when it was used last
  };
  /// A place where new rows need more room.
  struct Growth {
    uint32_t inst;
    asmjit::Label start, full;
  };

  static Gp x(uint8_t id) { return a64::x(id); }
  static Gp w(uint8_t id) { return a64::w(id); }
  static bool is32(Range r) { return r.hi <= UINT32_MAX; }
  static bool isAccumulator(const Inst& i) { return i.op == Op::Sum || i.op == Op::Count; }
  /// Adding zero undoes a sum, but nothing undoes a lookup or an insert, so with those rejected rows
  /// have to branch.
  static Strategy canRun(Strategy s, const ir::Function& fn) {
    const auto needsBranch = [](const Inst& i) {
      return (i.op >= Op::AddChecked && i.op <= Op::Narrow) || (i.op >= Op::SumWide && i.op <= Op::Max);
    };
    return s == Strategy::Branchless && (!fn.tables().empty() || std::ranges::any_of(fn.insts(), needsBranch)) ? Strategy::MergedBranch : s;
  }
  static constexpr uint64_t bitOf(Op op) { return uint64_t{1} << static_cast<unsigned>(op); }
  bool uses(std::initializer_list<Op> ops) const {
    return std::ranges::any_of(ops, [&](Op op) { return used_ & bitOf(op); });
  }
  static a64::Mem cursorField(const Inst& i) { // of an Insert, or of an Append or Upsert
    return a64::ptr(a64::x1, static_cast<int32_t>(i.b + (i.op == Op::Insert ? offsetof(HashTableAccess, cursor) : offsetof(RowAccess, cursor))));
  }
  static bool inRegister(const Inst& i) { return isAccumulator(i) && i.b == ir::kFrame; }
  /// Where several instructions change the same field, only one of them can have it in a register. No plan does that.
  /// Whether other workers may add to the same field, if the worker has no array for it. A new entry belongs to
  /// the worker that inserts it, but one that a lookup finds is shared.
  bool isShared(const Inst& i) const {
    return i.op >= Op::Sum && i.b != ir::kFrame && (fn_[{i.b}].op == Op::Lookup || fn_[{i.b}].op == Op::At);
  }
  bool selects() const { return !filters_.empty() || !bounds_.empty() || fn_.filtersText(); }

  uint8_t alloc(uint32_t preferred) {
    const uint32_t free = freeRegs_ & preferred ? freeRegs_ & preferred : freeRegs_ & kCalleeSaved;
    if (!free) return spill();
    const auto id = static_cast<uint8_t>(std::countr_zero(free));
    freeRegs_ &= ~(1u << id);
    usedRegs_ |= 1u << id;
    return id;
  }
  uint8_t allocFixed() {
    if (!(freeRegs_ & (kFixedFirst | kCalleeSaved))) throw CompileError("pipeline needs more registers than there are");
    return alloc(kFixedFirst);
  }
  uint8_t allocTemp() { return alloc(kTempFirst); }
  /// Whether `n` more registers can be fixed without leaving too few for what changes with each row.
  bool hasRoom(int n = 1) const {
    n += (wantsHashFactor_ && hashFactor_ == kNone) + (wantsTags_ && tags_ == kNone); // they are fixed in any case
    return std::popcount(freeRegs_ & (kFixedFirst | kCalleeSaved)) >= n && std::popcount(freeRegs_) - n >= kLeftFree;
  }

  /// Puts the value that was not used for the longest time on the stack and returns its register.
  uint8_t spill() {
    Slot* oldest = nullptr;
    for (Slot& s : slots_)
      if (canSpill(s) && (!oldest || s.touched < oldest->touched)) oldest = &s;
    if (!oldest) throw CompileError("pipeline needs more registers than there are");
    if (!oldest->spill && !isConstant(*oldest)) store(*oldest);
    return std::exchange(oldest->reg, kNone);
  }
  bool canSpill(const Slot& s) const { return s.reg != kNone && !s.held && !s.kept && s.usesLeft < kForever / 2; }
  void store(Slot& s) {
    if (!s.spill) s.spill = static_cast<uint16_t>(++spilled_);
    a_.str(x(s.reg), spillSlot(s));
  }
  bool isConstant(const Slot& s) const { return fn_.insts()[static_cast<size_t>(&s - slots_.data())].op == Op::Const; }
  static a64::Mem spillSlot(const Slot& s) { return a64::ptr(a64::sp, (s.spill - 1) * 8); }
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
    uint8_t state = kNone;
    if (uses({Op::Param}) && std::ranges::any_of(insts, [](const Inst& i) { return i.op == Op::Param && i.uses; })) {
      state = allocTemp();
      a_.ldr(x(state), a64::ptr(morsel_, offsetof(Morsel, state)));
    }
    a_.ldr(morsel_, a64::ptr(morsel_, offsetof(Morsel, columns)));
    wantsHashFactor_ = uses({Op::Lookup, Op::Upsert}), wantsTags_ = uses({Op::Lookup});
    if (uses({Op::Add, Op::Mul}))
      for (uint32_t i = 0; i < insts.size(); ++i)
        if (slots_[i].usesLeft && (immediateOperand(insts[i]) || shiftOperand(insts[i]))) --slots_[insts[i].b].usesLeft;
    for (uint32_t i = 0; i < insts.size(); ++i) {
      const Inst& inst = insts[i];
      Slot& s = slots_[i];
      if (inRegister(inst)) {
        if (!hasRoom()) continue;
        s.fixed = allocFixed();
        a_.mov(x(s.fixed), 0);
      } else if (inst.op == Op::Insert || inst.op == Op::Append) {
        if (!hasRoom()) continue;
        s.fixed = allocFixed();
        a_.ldr(x(s.fixed), cursorField(inst));
      } else if (inst.op == Op::Lookup || inst.op == Op::Upsert) {
        if (hashFactor_ == kNone) a_.mov(x(hashFactor_ = allocFixed()), HashTableBase::kHashFactor);
        if (tags_ == kNone && inst.op == Op::Lookup) a_.mov(x(tags_ = allocFixed()), reinterpret_cast<uint64_t>(kBloomTags.data()));
        const bool parted = inst.op == Op::Upsert && inst.bytes & ir::kParted;
        if (!hasRoom(parted ? 1 : 2)) continue;
        s.fixed = allocFixed();
        if (!parted) s.extra = allocFixed();
        loadDirectory(inst, s.fixed, s.extra);
      }
      if (!s.usesLeft) continue;
      if (const int needed = fixedFor(inst); needed && !hasRoom(needed)) {
        columns_ |= inst.op == Op::Load || inst.op == Op::Byte;
        bases_ |= columns_ || inst.op == Op::RowId;
        continue;
      }
      switch (inst.op) {
      case Op::Param: {
        const bool fixed = hasRoom(); // else it is read from the stack where it is needed
        s.reg = fixed ? allocFixed() : allocTemp();
        if (inst.b < 32760 && inst.b % 8 == 0) {
          a_.ldr(x(s.reg), a64::ptr(x(state), inst.b));
        } else {
          a_.mov(x(s.reg), inst.b);
          a_.ldr(x(s.reg), a64::ptr(x(state), x(s.reg)));
        }
        if (fixed) {
          s.usesLeft = kForever;
        } else {
          store(s);
          freeTemp(std::exchange(s.reg, kNone));
        }
        break;
      }
      case Op::At:
        if (inst.bytes & ir::kOwn) break;
        s.fixed = allocFixed();
        a_.ldr(x(s.fixed), a64::ptr(frame_, static_cast<int32_t>(inst.b + offsetof(DenseAccess, entries))));
        break;
      case Op::Map: {
        if (!inst.bytes && !maps_.is_valid()) maps_ = a_.new_label();
        if (!hasRoom()) break;
        mapAddress(inst, s.fixed = allocFixed());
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
    if (state != kNone) freeTemp(state);
    if (bases_ && selects()) base_ = base;
    else if (base != kNone) freeTemp(base);
    if (columns_) a_.mov(x(columnsAt_ = allocTemp()), morsel_);
    for (uint32_t i = 0; i < insts.size(); ++i) {
      Slot& s = slots_[i];
      if (insts[i].op != Op::Const || !s.usesLeft) continue;
      if (std::popcount(freeRegs_ & (kFixedFirst | kCalleeSaved)) <= 4) break; // every row computes the others again
      s.reg = allocFixed();
      s.usesLeft = kForever;
      a_.mov(x(s.reg), fn_.range({i}).lo);
    }
  }

  /// How many registers the instruction would like to have for the whole loop, apart from those that it gets anyway.
  int fixedFor(const Inst& i) const {
    switch (i.op) {
    case Op::At: return !(i.bytes & ir::kOwn);
    case Op::RowId: return selects();
    case Op::Byte: return 2;
    case Op::Load:
    case Op::Element: return 1;
    default: return 0;
    }
  }
  /// Calls f with the register that holds what Slot::fixed stands for, or with a temporary one after make(register).
  template <class Make, class F>
  void withFixed(uint8_t fixed, Make&& make, F&& f) {
    if (fixed != kNone) return f(fixed);
    const uint8_t t = allocTemp();
    make(t);
    f(t);
    freeTemp(t);
  }
  /// Where the entry for zero would be.
  void mapAddress(const Inst& i, uint8_t to) {
    if (i.bytes) return void(a_.mov(x(to), static_cast<uint64_t>(fn_.mapOrigin(i))));
    a_.adr(x(to), maps_);
    const int64_t bias = fn_.mapOrigin(i);
    if (bias) withImmediate(static_cast<uint64_t>(std::abs(bias)), [&](const auto& by) {
      if (bias > 0) a_.add(x(to), x(to), by.x);
      else a_.sub(x(to), x(to), by.x);
    });
  }
  void loadDirectory(const Inst& i, uint8_t directory, uint8_t shift) {
    static_assert(offsetof(HashTableAccess, shift) == offsetof(HashTableAccess, directory) + 8);
    static_assert(offsetof(RowAccess, shift) == offsetof(RowAccess, directory) + 8);
    const size_t at = i.b + (i.op == Op::Lookup ? offsetof(HashTableAccess, directory) : offsetof(RowAccess, directory));
    if (shift == kNone) {
      a_.ldr(x(directory), a64::ptr(frame_, static_cast<int32_t>(at)));
    } else if (at <= 504) {
      a_.ldp(x(directory), x(shift), a64::ptr(frame_, static_cast<int32_t>(at)));
    } else {
      a_.ldr(x(directory), a64::ptr(frame_, static_cast<int32_t>(at)));
      a_.ldr(x(shift), a64::ptr(frame_, static_cast<int32_t>(at + 8)));
    }
  }
  /// The address of the value in the row with number zero of the vector.
  void columnAddress(const Inst& i, uint8_t to) {
    a_.ldr(x(to), a64::ptr(x(columnsAt_), static_cast<int32_t>(i.a * sizeof(void*))));
    if (selects()) a_.add(x(to), x(to), x(base_), a64::lsl(std::countr_zero(i.op == Op::Byte ? 4u : elementBytes(i))));
  }

  /// Distance between the values of a column. A 16-byte load reads half of a string.
  static unsigned elementBytes(const Inst& load) { return load.bytes; }

  /// Additions take constants up to 24 bits without a register.
  bool immediateOperand(const Inst& add) const {
    if (add.op != Op::Add) return false;
    const Range r = fn_.range({add.b});
    return r.isPoint() && (a64::Utils::is_add_sub_imm(r.lo) || a64::Utils::is_add_sub_imm(-r.lo));
  }
  /// Multiplications by a power of two are shifts.
  bool shiftOperand(const Inst& mul) const {
    if (mul.op != Op::Mul) return false;
    const Range r = fn_.range({mul.b});
    return r.isPoint() && std::has_single_bit(r.lo);
  }

  /// Computes a value that is needed soon, but not before others are computed. Until then it may lie on the stack.
  void prepare(ValueId v) {
    get(v);
    slots_[v.index].held = false;
  }
  /// The same for a place that is not always reached, so nothing may move there: `t` gets what has no register.
  uint8_t look(ValueId v, uint8_t t) {
    const Slot& s = slots_[v.index];
    if (s.reg != kNone) return s.reg;
    if (isConstant(s)) a_.mov(x(t), fn_.range(v).lo);
    else a_.ldr(x(t), spillSlot(s));
    return t;
  }
  /// Registers of two values.
  std::pair<uint8_t, uint8_t> getBoth(ValueId a, ValueId b) {
    prepare(a);
    prepare(b);
    const uint8_t first = get(a);
    return {first, get(b)};
  }

  /// Register of a value, computed at its first use. It stays the same until `done`.
  uint8_t get(ValueId v) {
    Slot& s = slots_[v.index];
    s.held = true;
    s.touched = ++clock_;
    if (s.reg != kNone) return s.reg;
    if (s.spill) {
      a_.ldr(x(s.reg = allocTemp()), spillSlot(s));
      return s.reg;
    }
    const Inst& i = fn_[v];
    switch (i.op) {
    case Op::Load: {
      const uint8_t r = s.fixed != kNone ? allocTemp() : kNone;
      withFixed(s.fixed, [&](uint8_t t) { columnAddress(i, t); }, [&](uint8_t column) {
        s.reg = r != kNone ? r : allocTemp();
        switch (i.bytes) {
        case 1: a_.ldrb(w(s.reg), a64::ptr(x(column), row_)); break;
        case 2: a_.ldrh(w(s.reg), a64::ptr(x(column), row_, a64::lsl(1))); break;
        case 4: a_.ldr(w(s.reg), a64::ptr(x(column), row_, a64::lsl(2))); break;
        case 8: a_.ldr(x(s.reg), a64::ptr(x(column), row_, a64::lsl(3))); break;
        case 16:
          a_.add(x(s.reg), x(column), row_, a64::lsl(4));
          a_.ldr(x(s.reg), a64::ptr(x(s.reg), unsigned{i.offset}));
          break;
        default: throw CompileError("unsupported column width");
        }
      });
      break;
    }
    case Op::Const:
      s.reg = allocTemp();
      a_.mov(x(s.reg), fn_.range(v).lo);
      break;
    case Op::Byte:
      s.reg = allocTemp();
      withFixed(s.fixed, [&](uint8_t t) { columnAddress(i, t); }, [&](uint8_t column) { a_.ldr(w(s.reg), a64::ptr(x(column), row_, a64::lsl(2))); });
      if (i.offset) a_.add(x(s.reg), x(s.reg), unsigned{i.offset});
      withFixed(s.extra, [&](uint8_t t) { a_.ldr(x(t), a64::ptr(x(columnsAt_), static_cast<int32_t>(i.a * sizeof(void*)))); },
                [&](uint8_t text) { a_.ldrb(w(s.reg), a64::ptr(x(text), x(s.reg))); });
      break;
    case Op::RowId:
      s.reg = allocTemp();
      if (selects()) a_.add(x(s.reg), row_, x(s.extra != kNone ? s.extra : base_));
      else a_.mov(x(s.reg), row_);
      break;
    case Op::Bit: {
      const CondCode holds = compare(test({i.a}));
      s.reg = allocTemp();
      a_.cset(w(s.reg), holds);
      break;
    }
    case Op::And:
    case Op::Or: {
      const auto [l, r] = getBoth({i.a}, {i.b});
      done({i.a});
      done({i.b});
      s.reg = allocTemp();
      if (i.op == Op::And) a_.and_(w(s.reg), w(l), w(r));
      else a_.orr(w(s.reg), w(l), w(r));
      break;
    }
    case Op::AddChecked:
    case Op::SubChecked: {
      const auto [l, r] = getBoth({i.a}, {i.b});
      done({i.a});
      done({i.b});
      s.reg = allocTemp();
      if (i.op == Op::AddChecked) a_.adds(x(s.reg), x(l), x(r));
      else a_.subs(x(s.reg), x(l), x(r));
      a_.b_vs(overflow());
      break;
    }
    case Op::MulChecked: {
      const auto [l, r] = getBoth({i.a}, {i.b});
      const uint8_t high = allocTemp();
      a_.smulh(x(high), x(l), x(r));
      done({i.a});
      done({i.b});
      s.reg = allocTemp();
      a_.mul(x(s.reg), x(l), x(r));
      a_.cmp(x(high), x(s.reg), a64::asr(63)); // the upper half has to repeat the sign
      a_.b_ne(overflow());
      freeTemp(high);
      break;
    }
    case Op::Narrow: {
      const auto [low, high] = getBoth({i.a}, {i.b});
      a_.cmp(x(high), x(low), a64::asr(63));
      a_.b_ne(overflow());
      done({i.b});
      done({i.a});
      s.reg = allocTemp();
      if (s.reg != low) a_.mov(x(s.reg), x(low));
      break;
    }
    case Op::Float: emitFloat(i, s); break;
    case Op::Map: {
      const uint8_t at = get({i.a});
      withFixed(s.fixed, [&](uint8_t t) { mapAddress(i, t); }, [&](uint8_t map) {
        done({i.a});
        s.reg = allocTemp();
        if (i.bytes) a_.ldr(w(s.reg), a64::ptr(x(map), x(at), a64::lsl(2)));
        else a_.ldrb(w(s.reg), a64::ptr(x(map), x(at)));
      });
      break;
    }
    case Op::Param: throw CompileError("a parameter has no register");
    case Op::Add:
    case Op::Sub:
    case Op::Mul: {
      if (immediateOperand(i) || shiftOperand(i)) {
        const uint8_t l = get({i.a});
        done({i.a});
        s.reg = allocTemp(); // may reuse the operand's register
        const uint64_t r = fn_.range({i.b}).lo;
        if (i.op == Op::Add && a64::Utils::is_add_sub_imm(r)) a_.add(x(s.reg), x(l), r);
        else if (i.op == Op::Add) a_.sub(x(s.reg), x(l), -r);
        else a_.lsl(x(s.reg), x(l), std::countr_zero(r));
        break;
      }
      const ValueId l{i.a}, r{i.b};
      const auto [rl, rr] = getBoth(l, r);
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
      const auto make = [&](uint8_t t) {
        a_.mov(x(t), static_cast<int64_t>(static_cast<int32_t>(i.b)));
        a_.add(x(t), x(t), frame_);
      };
      if (std::has_single_bit(unsigned{i.offset})) {
        withFixed(s.fixed, make, [&](uint8_t array) {
          done({i.a});
          s.reg = allocTemp();
          a_.add(x(s.reg), x(array), x(index), a64::lsl(std::countr_zero(unsigned{i.offset})));
        });
      } else {
        const uint8_t stride = allocTemp();
        a_.mov(x(stride), unsigned{i.offset});
        withFixed(s.fixed, make, [&](uint8_t array) {
          done({i.a});
          s.reg = allocTemp();
          a_.madd(x(s.reg), x(index), x(stride), x(array));
        });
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
    s.held = false;
    if (--s.usesLeft == 0 && s.reg != kNone) {
      freeTemp(s.reg);
      s.reg = kNone;
    }
  }
  /// Whoever has a register now is needed for every match, so it stays there until the end.
  void keepAll() {
    for (Slot& s : slots_)
      if (s.reg != kNone && s.usesLeft) s.kept = true, s.usesLeft = kForever;
  }
  /// Puts everything on the stack that needs no register right now.
  void spillAll() {
    while (std::ranges::any_of(slots_, [&](const Slot& s) { return canSpill(s); })) freeTemp(spill());
  }

  asmjit::Label overflow() {
    if (!overflowUsed_) overflow_ = a_.new_label();
    overflowUsed_ = true;
    return overflow_;
  }

  void emitFloat(const Inst& i, Slot& s) {
    const auto op = static_cast<ir::FloatOp>(i.bytes);
    const auto [l, r] = getBoth({i.a}, {i.b});
    if (op == ir::FloatOp::FromInt) {
      a_.scvtf(a64::d0, x(l));
    } else if (op == ir::FloatOp::FromWide) {
      a_.ucvtf(a64::d0, x(l));
      a_.scvtf(a64::d1, x(r));
      a_.scvtf(a64::d2, x(l)); // if that is all of the number, the sum of the two parts would be less exact
      a_.cmp(x(r), x(l), a64::asr(63));
    } else {
      a_.fmov(a64::d0, x(l));
      a_.fmov(a64::d1, x(r));
    }
    done({i.a});
    done({i.b});
    s.reg = allocTemp();
    switch (op) {
    case ir::FloatOp::Add: a_.fadd(a64::d0, a64::d0, a64::d1); break;
    case ir::FloatOp::Sub: a_.fsub(a64::d0, a64::d0, a64::d1); break;
    case ir::FloatOp::Mul: a_.fmul(a64::d0, a64::d0, a64::d1); break;
    case ir::FloatOp::Div: a_.fdiv(a64::d0, a64::d0, a64::d1); break;
    case ir::FloatOp::FromInt: break;
    case ir::FloatOp::FromWide:
      a_.mov(x(s.reg), std::bit_cast<uint64_t>(0x1p64));
      a_.fmov(a64::d3, x(s.reg));
      a_.fmadd(a64::d0, a64::d1, a64::d3, a64::d0);
      a_.fcsel(a64::d0, a64::d2, a64::d0, CondCode::kEQ);
      break;
    case ir::FloatOp::Floor:
    case ir::FloatOp::Ceiling:
    case ir::FloatOp::Nearest:
      if (op == ir::FloatOp::Floor) a_.fcvtms(x(s.reg), a64::d0);
      else if (op == ir::FloatOp::Ceiling) a_.fcvtps(x(s.reg), a64::d0);
      else a_.fcvtas(x(s.reg), a64::d0);
      a_.fcmp(a64::d0, a64::d0); // not a number
      a_.b_vs(overflow());
      a_.cmn(x(s.reg), 1); // what is too large becomes the largest number, which no double is. Callers look for the smallest one
      a_.b_vs(overflow());
      return;
    default:
      a_.fcmp(a64::d0, a64::d1);
      a_.cset(w(s.reg), op == ir::FloatOp::Less ? CondCode::kMI : op == ir::FloatOp::LessEqual ? CondCode::kLS : CondCode::kEQ);
      return;
    }
    a_.fmov(x(s.reg), a64::d0);
  }

  void emitRoot(uint32_t index) {
    const Inst& i = fn_.insts()[index];
    Slot& s = slots_[index];
    if (i.op == Op::Lookup) {
      emitLookup(i, s);
    } else if (i.op == Op::Append) {
      emitAppend(index);
    } else if (i.op == Op::Upsert) {
      emitUpsert(index);
    } else if (i.op == Op::Init) {
      // emitUpsert has done it
    } else if (i.op == Op::SumWide) {
      emitSumWide(i);
    } else if (i.op == Op::SumFloat) {
      withTarget(i, [&](const a64::Mem& field) {
        a_.fmov(a64::d0, x(get({i.a})));
        a_.ldr(a64::d1, field);
        a_.fadd(a64::d0, a64::d1, a64::d0);
        a_.str(a64::d0, field);
      });
      done({i.a});
    } else if (i.op == Op::At) {
      emitAt(i, s);
    } else if (i.op == Op::Field) {
      if (s.usesLeft) emitField(i, s);
    } else if (i.op == Op::Min || i.op == Op::Max) {
      if (isShared(i)) {
        emitExtreme(i);
      } else {
        withTarget(i, [&](const a64::Mem& field) {
          const uint8_t v = get({i.a}), t = allocTemp();
          a_.ldr(x(t), field);
          a_.cmp(x(t), x(v));
          a_.csel(x(t), x(t), x(v), CondCode::kHS);
          a_.str(x(t), field);
          freeTemp(t);
        });
        done({i.a});
      }
    } else if (i.op == Op::Insert) {
      s.reg = allocTemp();
      s.held = true;
      withFixed(s.fixed, [&](uint8_t t) { a_.ldr(x(t), cursorField(i)); }, [&](uint8_t cursor) {
        a_.mov(x(s.reg), x(cursor));
        a_.add(x(cursor), x(cursor), unsigned{i.offset});
        if (s.fixed == kNone) a_.str(x(cursor), cursorField(i));
      });
      clear(x(s.reg), offsetof(EntryHeader, key) + i.bytes, i.offset);
      s.held = false;
      if (!s.usesLeft) freeTemp(std::exchange(s.reg, kNone));
    } else if (i.op == Op::Store) {
      const uint8_t v = get({i.a});
      write(i.bytes, v, a64::ptr(x(get({i.b})), unsigned{i.offset}));
      done({i.a});
      done({i.b});
    } else if (i.op == Op::StoreNew) {
      const uint8_t v = get({i.a}), address = get({i.b}), now = allocTemp();
      const auto field = a64::ptr(x(address), unsigned{i.offset});
      const asmjit::Label same = a_.new_label();
      switch (i.bytes) {
      case 1: a_.ldrb(w(now), field); break;
      case 2: a_.ldrh(w(now), field); break;
      case 4: a_.ldr(w(now), field); break;
      default: a_.ldr(x(now), field);
      }
      if (i.bytes == 8) a_.cmp(x(now), x(v));
      else a_.cmp(w(now), w(v));
      a_.b_eq(same);
      write(i.bytes, v, field);
      a_.bind(same);
      freeTemp(now);
      done({i.a});
      done({i.b});
    } else if (i.op == Op::Claim) {
      emitClaim(i);
    } else if (i.op == Op::Filter) {
      if (strategy_ == Strategy::ShortCircuit) {
        for (ValueId p : fn_.operands(i))
          if (slots_[p.index].usesLeft) a_.b(asmjit::arm::negate_cond(compare(test(p))), skip_);
      } else if (setsFlags_) {
        // Operands have to be there before the first comparison, so there should not be too many.
        for (auto all = fn_.operands(i); !all.empty(); all = all.subspan(std::min<size_t>(all.size(), 3)))
          mergeFilter(all.first(std::min<size_t>(all.size(), 3)));
      } else {
        mergeFilter(fn_.operands(i));
      }
    } else if (inRegister(i)) {
      if (s.fixed != kNone) return accumulate(i, x(s.fixed));
      prepare(i);
      const auto field = a64::ptr(frame_, unsigned{i.offset});
      const uint8_t t = allocTemp();
      a_.ldr(x(t), field);
      accumulate(i, x(t));
      a_.str(x(t), field);
      freeTemp(t);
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

  /// Calls f(field) for the field of an aggregate that no other worker changes.
  template <class F>
  void withTarget(const Inst& i, F&& f) {
    if (mask_ != kNone) throw CompileError("only sums and counts can do without a branch");
    f(a64::ptr(i.b == ir::kFrame ? frame_ : x(get({i.b})), unsigned{i.offset}));
    if (i.b != ir::kFrame) done({i.b});
  }

  void emitSumWide(const Inst& i) {
    const uint8_t v = get({i.a}), low = allocTemp();
    if (isShared(i)) {
      needAtomics();
      const uint8_t field = allocTemp();
      a_.add(x(field), x(get({i.b})), unsigned{i.offset});
      a_.ldadd(x(v), x(low), a64::ptr(x(field)));
      a_.adds(x(low), x(low), x(v)); // the carry of what the instruction before has done
      a_.asr(x(low), x(v), 63);
      a_.adc(x(low), x(low), a64::xzr);
      a_.add(x(field), x(field), 8);
      a_.stadd(x(low), a64::ptr(x(field)));
      freeTemp(field);
      done({i.b});
    } else {
      withTarget(i, [&](const a64::Mem& field) {
        const uint8_t sign = allocTemp();
        const auto upper = a64::ptr(i.b == ir::kFrame ? frame_ : x(get({i.b})), unsigned{i.offset} + 8);
        a_.ldr(x(low), field);
        a_.asr(x(sign), x(v), 63);
        a_.adds(x(low), x(low), x(v));
        a_.str(x(low), field);
        a_.ldr(x(low), upper); // leaves the carry alone
        a_.adc(x(low), x(low), x(sign));
        a_.str(x(low), upper);
        freeTemp(sign);
      });
    }
    freeTemp(low);
    done({i.a});
  }

  /// Leaves the address of a new row in the register of the instruction.
  void emitAppend(uint32_t index) {
    const Inst& i = fn_.insts()[index];
    Slot& s = slots_[index];
    s.reg = allocTemp();
    s.held = true;
    const uint8_t limit = allocTemp();
    const asmjit::Label start = a_.new_label();
    a_.bind(start); // after everything that may put registers on the stack, because that must not happen twice
    if (s.fixed == kNone) a_.ldr(x(s.reg), cursorField(i));
    a_.ldr(x(limit), a64::ptr(frame_, static_cast<int32_t>(i.b + offsetof(RowAccess, limit))));
    a_.cmp(x(s.fixed != kNone ? s.fixed : s.reg), x(limit));
    a_.b_hs(growthOf(index, start));
    if (s.fixed != kNone) {
      a_.mov(x(s.reg), x(s.fixed));
      a_.add(x(s.fixed), x(s.fixed), unsigned{i.offset});
    } else {
      a_.add(x(limit), x(s.reg), unsigned{i.offset});
      a_.str(x(limit), cursorField(i));
    }
    freeTemp(limit);
    s.held = false;
    if (!s.usesLeft) freeTemp(std::exchange(s.reg, kNone));
  }

  /// The same steps as RowStore::hashOf, and then a walk along the chain.
  void emitUpsert(uint32_t index) {
    const auto insts = fn_.insts();
    const Inst& i = insts[index];
    Slot& s = slots_[index];
    const auto keys = fn_.keysOf(i);
    uint32_t end = index + 1;
    while (end < insts.size() && insts[end].op == Op::Init) ++end;
    // Whatever is computed here has to be there on both paths.
    for (uint32_t n = index + 1; n < end; ++n) prepare({insts[n].a});
    for (ValueId k : keys) prepare(k);
    for (ValueId k : keys) get(k);

    const asmjit::Label start = a_.new_label(), walk = a_.new_label(), next = a_.new_label(), insert = a_.new_label(), found = a_.new_label();
    const uint8_t row = allocTemp(), slot = allocTemp(), t = allocTemp();
    a_.bind(start);
    for (size_t k = 0; k < keys.size(); ++k) {
      const Gp key = x(get(keys[k]));
      if (k) {
        a_.eor(x(slot), key, x(slot), a64::ror(RowStore::kHashTurn));
        a_.mul(x(slot), x(slot), x(hashFactor_));
      } else {
        a_.mul(x(slot), key, x(hashFactor_));
      }
    }
    if (i.bytes & ir::kParted) {
      static_assert(sizeof(RowPart) == 16 && offsetof(RowPart, limit) == offsetof(RowPart, cursor) + 8);
      if (s.fixed == kNone) loadDirectory(i, row, kNone);
      a_.lsr(x(slot), x(slot), 64 - kRowPartBits);
      a_.add(x(slot), x(s.fixed == kNone ? row : s.fixed), x(slot), a64::lsl(4));
      a_.ldp(x(row), x(t), a64::ptr(x(slot)));
      a_.cmp(x(row), x(t));
      a_.b_hs(growthOf(index, start));
      a_.add(x(t), x(row), unsigned{i.offset});
      a_.str(x(t), a64::ptr(x(slot)));
      return emitNewGroup(index, end, row, slot, t);
    }
    if (s.fixed != kNone) {
      a_.lsr(x(slot), x(slot), x(s.extra));
      a_.add(x(slot), x(s.fixed), x(slot), a64::lsl(3));
    } else {
      loadDirectory(i, row, t);
      a_.lsr(x(slot), x(slot), x(t));
      a_.add(x(slot), x(row), x(slot), a64::lsl(3));
    }
    a_.ldr(x(row), a64::ptr(x(slot)));
    a_.bind(walk);
    a_.cbz(x(row), insert);
    for (size_t k = 0; k < keys.size(); ++k) {
      a_.ldr(x(t), a64::ptr(x(row), static_cast<int32_t>(kGroupKeysAt + k * sizeof(uint64_t))));
      a_.cmp(x(t), x(get(keys[k])));
      if (k + 1 < keys.size()) a_.b_ne(next);
    }
    a_.b_eq(found);
    a_.bind(next);
    a_.ldr(x(row), a64::ptr(x(row)));
    a_.b(walk);

    a_.bind(insert);
    a_.ldr(x(row), cursorField(i));
    a_.ldr(x(t), a64::ptr(frame_, static_cast<int32_t>(i.b + offsetof(RowAccess, limit))));
    a_.cmp(x(row), x(t));
    a_.b_hs(growthOf(index, start));
    a_.add(x(t), x(row), unsigned{i.offset});
    a_.str(x(t), cursorField(i));
    a_.ldr(x(t), a64::ptr(x(slot)));
    a_.str(x(t), a64::ptr(x(row)));
    a_.str(x(row), a64::ptr(x(slot)));
    emitNewGroup(index, end, row, slot, t, found);
  }
  /// Fills the row, in which everything after the keys and before the instruction `end` is zero. Those who have `found` theirs skip it.
  void emitNewGroup(uint32_t index, uint32_t end, uint8_t row, uint8_t slot, uint8_t t, std::optional<asmjit::Label> found = {}) {
    const auto insts = fn_.insts();
    const Inst& i = insts[index];
    Slot& s = slots_[index];
    const auto keys = fn_.keysOf(i);
    for (size_t k = 0; k < keys.size(); ++k) a_.str(x(get(keys[k])), a64::ptr(x(row), static_cast<int32_t>(kGroupKeysAt + k * sizeof(uint64_t))));
    clear(x(row), static_cast<uint32_t>(kGroupKeysAt + keys.size() * sizeof(uint64_t)), i.offset);
    for (uint32_t n = index + 1; n < end; ++n) write(insts[n].bytes, look({insts[n].a}, t), a64::ptr(x(row), unsigned{insts[n].offset}));
    if (found) a_.bind(*found);
    freeTemp(t);
    freeTemp(slot);
    s.reg = row;
    for (ValueId k : keys) done(k);
    for (uint32_t n = index + 1; n < end; ++n) done({insts[n].a}), --s.usesLeft;
    if (!s.usesLeft) freeTemp(std::exchange(s.reg, kNone));
  }

  asmjit::Label growthOf(uint32_t inst, asmjit::Label start) {
    return growths_.emplace_back(inst, start, a_.new_label()).full;
  }

  /// Calls growRows and then takes up the instruction anew. All registers that a call may change are saved.
  void emitGrowth(const Growth& g, const asmjit::Label& exit) {
    const Inst& i = fn_.insts()[g.inst];
    const Slot& s = slots_[g.inst];
    constexpr int32_t kBytes = 160;
    a_.bind(g.full);
    if (i.op == Op::Append && s.fixed != kNone) a_.str(x(s.fixed), cursorField(i));
    a_.sub(a64::sp, a64::sp, kBytes);
    for (uint8_t r = 0; r < 18; r += 2) a_.stp(x(r), x(static_cast<uint8_t>(r + 1)), a64::ptr(a64::sp, r * 8));
    a_.str(a64::x30, a64::ptr(a64::sp, 144));
    a_.mov(a64::x16, i.b);
    a_.add(a64::x0, frame_, a64::x16);
    a_.mov(a64::x16, reinterpret_cast<uint64_t>(&growRows));
    a_.blr(a64::x16);
    a_.str(a64::x0, a64::ptr(a64::sp, 152)); // the result has eight bits
    for (uint8_t r = 0; r < 18; r += 2) a_.ldp(x(r), x(static_cast<uint8_t>(r + 1)), a64::ptr(a64::sp, r * 8));
    a_.ldr(a64::x30, a64::ptr(a64::sp, 144));
    a_.ldrb(morsel_.w(), a64::ptr(a64::sp, 152)); // is free
    a_.add(a64::sp, a64::sp, kBytes);
    const asmjit::Label full = a_.new_label();
    a_.cbz(morsel_.w(), full);
    if (i.op == Op::Append && s.fixed != kNone) a_.ldr(x(s.fixed), cursorField(i));
    if (i.op == Op::Upsert && s.fixed != kNone) loadDirectory(i, s.fixed, s.extra);
    a_.b(g.start);
    a_.bind(full);
    a_.mov(a64::w0, static_cast<uint32_t>(Status::Full));
    a_.b(exit);
  }

  void write(uint8_t bytes, uint8_t v, const a64::Mem& to) {
    switch (bytes) {
    case 1: a_.strb(w(v), to); break;
    case 2: a_.strh(w(v), to); break;
    case 4: a_.str(w(v), to); break;
    case 8: a_.str(x(v), to); break;
    default: throw CompileError("unsupported field width");
    }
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
    const bool optional = i.bytes & ir::kOptional && !(i.bytes & ir::kInside);
    const uint8_t key = get({i.a});
    const uint8_t t = allocTemp();
    if (!(i.bytes & ir::kInside)) {
      a_.ldr(x(t), a64::ptr(frame_, static_cast<int32_t>(i.b + offsetof(DenseAccess, count))));
      a_.cmp(x(key), x(t));
      if (!optional) a_.b_hs(skip_);
    }
    if (s.usesLeft) {
      if (i.bytes & ir::kOwn) a_.mov(x(t), x(key));
      else withFixed(s.fixed, [&](uint8_t to) { a_.ldr(x(to), a64::ptr(frame_, static_cast<int32_t>(i.b + offsetof(DenseAccess, entries)))); },
                     [&](uint8_t entries) { entryAddress(x(t), x(entries), x(key), i.offset); });
      if (optional) { // the flags are still those of the comparison
        const uint8_t none = allocTemp();
        a_.mov(x(none), reinterpret_cast<uint64_t>(ir::kNoDenseEntry));
        a_.csel(x(t), x(t), x(none), CondCode::kLO);
        freeTemp(none);
      }
      s.reg = t;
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
    const Gp address = x(get({i.a}));
    s.touched = ++clock_;
    const uint8_t r = allocTemp();
    readField(i, address, r);
    s.reg = r;
    done({i.a});
  }
  void readField(const Inst& i, const Gp& address, uint8_t to) {
    const auto field = a64::ptr(address, unsigned{i.offset});
    switch (i.bytes) {
    case 1: a_.ldrb(w(to), field); break;
    case 2: a_.ldrh(w(to), field); break;
    case 4: a_.ldr(w(to), field); break;
    case 8: a_.ldr(x(to), field); break;
    default: throw CompileError("unsupported field width");
    }
  }

  /// One atomic instruction, because other workers may change the field as well.
  void emitExtreme(const Inst& i) {
    needAtomics();
    const uint8_t v = get({i.a});
    const uint8_t field = allocTemp();
    a_.add(x(field), x(get({i.b})), unsigned{i.offset});
    const asmjit::Label same = a_.new_label();
    const auto of = [&](uint8_t r) { return i.bytes == 8 ? x(r) : w(r); };
    if (i.checked) { // most values change nothing. Then it is enough to read the field, which all workers can do at the same time
      const uint8_t now = allocTemp();
      a_.ldr(of(now), a64::ptr(x(field)));
      a_.cmp(of(now), of(v));
      a_.b(i.op == Op::Min ? CondCode::kLS : CondCode::kHS, same);
      freeTemp(now);
    }
    if (i.op == Op::Min) a_.stumin(of(v), a64::ptr(x(field)));
    else a_.stumax(of(v), a64::ptr(x(field)));
    a_.bind(same);
    freeTemp(field);
    done({i.a});
    done({i.b});
  }

  void emitClaim(const Inst& i) {
    needAtomics();
    const uint8_t v = get({i.a});
    const uint8_t t = allocTemp();
    a_.add(x(t), x(get({i.b})), unsigned{i.offset});
    switch (i.bytes) {
    case 1: a_.swpb(w(v), w(t), a64::ptr(x(t))); break;
    case 2: a_.swph(w(v), w(t), a64::ptr(x(t))); break;
    case 4: a_.swp(w(v), w(t), a64::ptr(x(t))); break;
    default: a_.swp(x(v), x(t), a64::ptr(x(t)));
    }
    if (!repeatedUsed_) repeated_ = a_.new_label();
    repeatedUsed_ = true;
    a_.cbnz(i.bytes == 8 ? x(t) : w(t), repeated_);
    freeTemp(t);
    done({i.a});
    done({i.b});
  }

  void needAtomics() const {
    if (!a_.code()->cpu_features().arm().has_lse()) throw CompileError("joins need a CPU with LSE atomics (Armv8.1)");
  }

  /// The same steps as HashTableBase::find. With kEach, a row that drops out later comes back for the next match.
  void emitLookup(const Inst& i, Slot& table) {
    const bool each = i.bytes & ir::kEach, optional = i.bytes & ir::kOptional, wide = (i.bytes & 15) == 8;
    const uint8_t key = get({i.a});
    // Registers keep their values from one match to the next, or nearly all values are on the stack.
    const bool scarce = each && std::popcount(freeRegs_) < kLeftFree + 2;
    if (scarce) spillAll();
    const uint8_t entry = allocTemp(), t = allocTemp();
    table.reg = entry;
    table.held = true;
    table.touched = ++clock_;
    Slot& keySlot = slots_[i.a];
    if (scarce && !keySlot.spill && !isConstant(keySlot)) store(keySlot);
    const asmjit::Label chain = a_.new_label(), found = a_.new_label(), none = optional ? a_.new_label() : skip_;
    a_.mul(x(entry), x(key), x(hashFactor_));
    a_.ubfx(x(t), x(entry), HashTableBase::kTagShift, HashTableBase::kTagBits);
    a_.ldrh(w(t), a64::ptr(x(tags_), x(t), a64::lsl(1)));
    if (table.fixed != kNone) {
      a_.lsr(x(entry), x(entry), x(table.extra));
      a_.ldr(x(entry), a64::ptr(x(table.fixed), x(entry), a64::lsl(3)));
    } else {
      const uint8_t directory = allocTemp(), shift = allocTemp();
      loadDirectory(i, directory, shift);
      a_.lsr(x(entry), x(entry), x(shift));
      a_.ldr(x(entry), a64::ptr(x(directory), x(entry), a64::lsl(3)));
      freeTemp(directory);
      freeTemp(shift);
    }
    a_.bics(a64::xzr, x(t), x(entry)); // tag bits that the slot lacks
    a_.b_ne(none);
    a_.lsr(x(entry), x(entry), 16);
    const auto sized = [&](uint8_t id) { return wide ? x(id) : w(id); };
    const auto compareKey = [&] {
      a_.ldr(sized(t), a64::ptr(x(entry), offsetof(EntryHeader, key)));
      a_.cmp(sized(t), sized(key));
      a_.b_eq(found);
    };
    const auto follow = [&] { a_.ldr(x(entry), a64::ptr(x(entry), offsetof(EntryHeader, next))); };
    a_.bind(chain);
    compareKey();
    follow();
    a_.cbnz(x(entry), chain);
    if (optional) {
      a_.bind(none);
      a_.mov(x(entry), reinterpret_cast<uint64_t>(ir::kNoEntry));
    }
    if (!each) {
      if (!optional) a_.b(skip_);
      a_.bind(found);
      freeTemp(t);
      table.held = false;
      done({i.a});
      if (!table.usesLeft) freeTemp(std::exchange(table.reg, kNone));
      return;
    }
    a_.b(optional ? found : skip_);
    const asmjit::Label again = a_.new_label(), rest = a_.new_label();
    a_.bind(again);
    if (scarce) {
      if (!table.spill) table.spill = static_cast<uint16_t>(++spilled_);
      a_.ldr(x(entry), spillSlot(table));
      if (isConstant(keySlot)) a_.mov(x(key), fn_.range({i.a}).lo);
      else a_.ldr(x(key), spillSlot(keySlot));
    }
    a_.bind(rest);
    follow();
    if (optional) {
      a_.cmp(x(entry), ir::kNoLink);
      a_.b_ls(skip_);
    } else {
      a_.cbz(x(entry), skip_);
    }
    compareKey();
    a_.b(rest);
    a_.bind(found);
    freeTemp(t);
    table.held = false;
    skip_ = again;
    if (!scarce) {
      table.usesLeft = std::max(table.usesLeft, 1u); // the next match needs it
      keepAll();
      return;
    }
    store(table);
    done({i.a});
    if (!table.usesLeft) freeTemp(std::exchange(table.reg, kNone));
  }

  /// The predicates of the first filter, unless something has an effect before.
  std::span<const ValueId> firstPredicates() const {
    const auto root = std::ranges::find_if(fn_.insts(), [](const Inst& i) { return i.op >= Op::Filter; });
    return root->op == Op::Filter ? fn_.operands(*root) : std::span<const ValueId>();
  }
  /// Whether something computes with the outcome.
  bool isValue(ValueId predicate) const {
    return fn_[predicate].uses > 1 && std::ranges::any_of(fn_.insts(), [&](const Inst& i) { return i.op == Op::Bit && i.uses && i.a == predicate.index; });
  }

  /// Takes predicates that have the same outcome for all rows out of the first filter.
  void liftGuards() {
    if (!uses({Op::Param})) return;
    for (ValueId p : firstPredicates()) {
      if (fn_[p].op != Op::InRange || fn_[{fn_[p].a}].op != Op::Param || isValue(p)) continue;
      guards_.push_back({fn_[{fn_[p].a}].b, fn_.interval(fn_[p]).lo, fn_.interval(fn_[p]).hi});
      slots_[fn_[p].a].usesLeft -= std::exchange(slots_[p.index].usesLeft, 0);
    }
  }

  /// An operand of a comparison as the sum of another one and a constant.
  struct Shifted {
    ValueId v;
    uint64_t by = 0;
  };
  Shifted shifted(uint32_t index) const {
    const Inst& i = fn_[{index}];
    return i.op == Op::Add && fn_[{i.b}].op == Op::Const ? Shifted{{i.a}, fn_.range({i.b}).lo} : Shifted{{index}};
  }
  /// Whether the runtime makes the column, after the filters.
  bool isDerived(const Inst& load) const { return std::ranges::contains(fn_.texts(), load.a, &TextFilter::into); }
  /// A comparison of a column and a parameter.
  void pushDownBound(ValueId p) {
    Shifted x = shifted(fn_[p].a), k = shifted(fn_[p].b);
    const bool swapped = fn_[x.v].op == Op::Param;
    if (swapped) std::swap(x, k);
    const Inst &load = fn_[x.v], &param = fn_[k.v];
    if (load.op != Op::Load || load.bytes > 4 || param.op != Op::Param || isDerived(load)) return;
    if (x.by > INT64_MAX || fn_.range(k.v).hi > UINT64_MAX - k.by) return;
    using Test = BoundFilter::Test;
    Test test;
    switch (static_cast<ir::Relation>(fn_[p].bytes)) {
    case ir::Relation::Less: test = swapped ? Test::Greater : Test::Less; break;
    case ir::Relation::LessEqual: test = swapped ? Test::GreaterEqual : Test::LessEqual; break;
    case ir::Relation::Equal: test = Test::Equal; break;
    default: return;
    }
    bounds_.push_back({load.a, load.bytes, test, param.b, x.by, k.by});
    for (const uint32_t operand : {fn_[p].a, fn_[p].b}) drop(operand, slots_[p.index].usesLeft);
    slots_[p.index].usesLeft = 0;
  }
  /// Somebody does not need the value any more, and if nobody does, it does not need its operands.
  void drop(uint32_t index, uint32_t uses) {
    if ((slots_[index].usesLeft -= uses) || fn_[{index}].op != Op::Add) return;
    drop(fn_[{index}].a, 1), drop(fn_[{index}].b, 1);
  }

  /// Moves predicates on plain columns out of the first filter.
  void pushDownFilter() {
    for (ValueId p : firstPredicates()) {
      if (filters_.size() + bounds_.size() == PipelineCode::kMaxFilters) return;
      if (isValue(p)) continue;
      if (fn_[p].op == Op::Compare) pushDownBound(p);
      const Inst& load = fn_[{fn_[p].a}];
      if (fn_[p].op != Op::InRange || !slots_[p.index].usesLeft || load.op != Op::Load || load.bytes > 4 || isDerived(load)) continue;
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
      prepare(other);
      prepare(v);
      get(other);
      return {get(v), is32(fn_.range(v)) && is32(fn_.range(other)), kPasses[p.bytes], 0, v, other};
    }
    if (p.op != Op::InRange) throw CompileError("filter operand is not a predicate");
    const Range known = fn_.known(p), want = fn_.interval(p);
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
    if (setsFlags_) {
      const auto forEachOperand = [&](auto&& f) {
        for (ValueId p : predicates) {
          f({fn_[p].a});
          if (fn_[p].op == Op::Compare) f({fn_[p].b});
        }
      };
      forEachOperand([&](ValueId v) { prepare(v); });
      forEachOperand([&](ValueId v) { get(v); });
    }
    // The first comparison takes 12-bit immediates and the others 5-bit ones, so start with the largest.
    const auto first = std::ranges::max_element(predicates, {}, [&](ValueId p) { return immediateOf(p); });
    CondCode passes = compare(test(*first));
    for (auto p = predicates.begin(); p != predicates.end(); ++p)
      if (p != first) passes = compareIf(passes, test(*p));

    if (strategy_ != Strategy::Branchless) {
      a_.b(asmjit::arm::negate_cond(passes), skip_);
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
    const Range known = fn_.known(p), want = fn_.interval(p);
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
    a_.adds(d, l, r);
    a_.b_hs(overflow()); // carry set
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
  Emitter& a_;
  std::pmr::vector<Slot> slots_;
  std::pmr::vector<ColumnFilter> filters_;
  std::pmr::vector<BoundFilter> bounds_;
  std::pmr::vector<Guard> guards_;
  const Gp morsel_ = a64::x0, frame_ = a64::x1, cursor_ = a64::x2, end_ = a64::x3;
  Gp row_ = cursor_; // VectorFilter: a temporary with the selected row
  const asmjit::Label nextRow_ = a_.new_label();
  asmjit::Label skip_ = nextRow_; // where a row goes that drops out: to the next match if there can be several
  asmjit::Label overflow_;
  bool overflowUsed_ = false;
  asmjit::Label repeated_;
  bool repeatedUsed_ = false;
  uint8_t mask_ = kNone; // Branchless: all ones if the current row passed the filters, else zero
  uint8_t selection_ = kNone;
  bool columns_ = false, bases_ = false;       // some column has no register for its address; or for the vector's first row
  uint8_t columnsAt_ = kNone, base_ = kNone;   // what it is computed from then
  uint64_t used_ = 0;                          // one bit for each Op that occurs
  bool setsFlags_ = false;                     // computing a value can change the flags
  uint32_t spilled_ = 0, clock_ = 0;
  std::pmr::vector<Growth> growths_{filters_.get_allocator()};
  uint8_t hashFactor_ = kNone, tags_ = kNone; // set if there is a lookup
  bool wantsHashFactor_ = false, wantsTags_ = false; // some instruction needs them
  asmjit::Label maps_; // if there is one
  size_t codeBytes_ = 0;
  uint32_t freeRegs_ = kFixedFirst | kTempFirst | kCalleeSaved, usedRegs_ = 0;
};

} // namespace

struct Compiler::Backend {
  struct Memory : CodeMemory {
    asmjit::JitRuntime runtime;
    void release(void* code) noexcept override { runtime.release(code); }
  };
  std::shared_ptr<Memory> memory = std::make_shared<Memory>();
  std::shared_ptr<CodeMemory> shared = memory;
  asmjit::JitRuntime& runtime = memory->runtime;
  asmjit::CodeHolder code;
  FirstError errors;
  Emitter emitter;
  size_t entry = 0, codeBytes = 0; // of the last function
};

namespace {
void check(asmjit::Error err) {
  if (err != asmjit::Error::kOk) throw CompileError(std::format("asmjit: cannot publish code, error {}", static_cast<unsigned>(err)));
}
} // namespace

Compiler::Compiler() : backend_(std::make_unique<Backend>()) {
  Backend& b = *backend_;
  b.code.init(b.runtime.environment(), b.runtime.cpu_features());
  b.code.set_error_handler(&b.errors);
  b.code.attach(&b.emitter.assembler);
}

Compiler::~Compiler() = default;

PipelineCode Compiler::generate(const ir::Function& fn, Strategy strategy, CodeBlock& block) {
  Backend& b = *backend_;
  b.errors.clear();
  b.code.reinit(); // keeps buffers and the attached assembler
  Lowering lowering(fn, strategy, b.emitter, &arena_);
  const asmjit::Label entry = lowering.run();
  b.errors.rethrow();
  PipelineCode result;
  result.filterCount = static_cast<uint32_t>(lowering.filters().size());
  std::ranges::copy(lowering.filters(), result.filters.begin());
  result.bounds.assign(lowering.bounds());
  result.guards.assign(lowering.guards());
  if (!fn.texts().empty()) result.texts.assign(fn.texts().begin(), fn.texts().end());
  if (!fn.rowMerges().empty()) result.rowMerges.assign(fn.rowMerges().begin(), fn.rowMerges().end());
  const auto reads = [&](uint32_t column) {
    if (column >= PipelineCode::kMaxColumns) throw CompileError("pipeline reads a column with too large a number");
    result.columns[column / 64] |= uint64_t{1} << column % 64;
  };
  for (const TextFilter& t : fn.texts()) {
    reads(t.column);
    if (t.into == TextFilter::kSelect) continue;
    if (t.into >= PipelineCode::kMaxColumns) throw CompileError("pipeline reads too many columns");
    result.columnCount = std::max(result.columnCount, t.into + 1);
  }
  for (const Inst& i : fn.insts())
    if ((i.op == Op::Load || i.op == Op::Byte) && std::ranges::none_of(fn.texts(), [&](const TextFilter& t) { return t.into == i.a; })) reads(i.a);
  result.tables.assign(fn.tables());
  result.ownSums.assign(fn.ownSums());
  result.merges.assign(fn.merges());
  result.frameBytes = fn.frameBytes();
  result.codeBytes = static_cast<uint32_t>(b.code.code_size());
  b.entry = b.code.label_offset(entry);
  b.codeBytes = lowering.codeBytes() ? lowering.codeBytes() : b.code.text_section()->buffer().size();
  if (batching_) {
    // The code does not depend on where it lies, and everything is in one section. So it can just be copied.
    if (b.code.has_unresolved_fixups() || b.code.has_reloc_entries()) throw CompileError("asmjit: the code cannot be moved");
    const auto& text = b.code.text_section()->buffer();
    const auto* begin = reinterpret_cast<const std::byte*>(text.data());
    constexpr size_t kAlign = 64; // of a block
    batch_.resize((batch_.size() + kAlign - 1) / kAlign * kAlign);
    result.entry = batch_.size() + b.entry;
    batch_.insert(batch_.end(), begin, begin + text.size());
    return result;
  }
  // Copies the code into MAP_JIT memory, toggling write permission and flushing the instruction cache.
  void* memory;
  check(b.runtime.add(&memory, &b.code));
  block = CodeBlock(b.shared, memory);
  result.entry = b.entry;
  result.fn = reinterpret_cast<PipelineFn>(block.begin() + b.entry);
  return result;
}

CodeBlock Compiler::publishBatch() {
  Backend& b = *backend_;
  asmjit::JitAllocator& allocator = b.runtime.allocator();
  asmjit::JitAllocator::Span span;
  check(allocator.alloc(asmjit::Out(span), batch_.size()));
  CodeBlock block(b.shared, span.rx());
  check(allocator.write(span, 0, batch_.data(), batch_.size()));
  return block;
}

size_t Compiler::lastEntry() const { return backend_->entry / sizeof(uint32_t); }

std::span<const uint32_t> Compiler::lastCode() const {
  const auto& text = backend_->code.text_section()->buffer();
  return {reinterpret_cast<const uint32_t*>(text.data()), backend_->codeBytes / sizeof(uint32_t)};
}

} // namespace umb
