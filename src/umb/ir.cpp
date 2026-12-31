#include "umb/ir.h"

#include <algorithm>
#include <format>
#include <limits>

namespace umb::ir {

namespace {
constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();
constexpr bool productFits(uint64_t a, uint64_t b) {
  uint64_t r;
  return !__builtin_mul_overflow(a, b, &r);
}
} // namespace

ValueId Function::append(Inst inst, Range range) {
  insts_.push_back(inst);
  ranges_.push_back(range);
  return {static_cast<uint32_t>(insts_.size() - 1)};
}

ValueId Function::constant(uint64_t v) { return append({.op = Op::Const}, {v, v}); }

ValueId Function::load(uint32_t column, uint8_t bytes, Range range) {
  if (range.isPoint()) return constant(range.lo);
  for (uint32_t i = 0; i < insts_.size(); ++i) // a pipeline reads a handful of columns
    if (insts_[i].op == Op::Load && insts_[i].a == column) return {i};
  return append({.op = Op::Load, .bytes = bytes, .a = column}, range);
}

ValueId Function::inRange(ValueId v, Range interval) {
  const Range r = range(v);
  const Range clipped{std::max(interval.lo, r.lo), std::min(interval.hi, r.hi)};
  if (interval.isEmpty() || clipped.isEmpty()) return constant(0);
  if (clipped == r) return constant(1);
  intervals_.push_back(clipped);
  return append({.op = Op::InRange, .a = v.index, .b = static_cast<uint32_t>(intervals_.size() - 1)}, {0, 1});
}

ValueId Function::mul(ValueId a, ValueId b) {
  const Range x = range(a), y = range(b);
  if (!productFits(x.hi, y.hi)) throw CompileError("product may exceed 64 bits");
  const Range r{x.lo * y.lo, x.hi * y.hi};
  if (r.isPoint()) return constant(r.lo);
  return append({.op = Op::Mul, .a = a.index, .b = b.index}, r);
}

void Function::filter(std::span<const ValueId> predicates) {
  if (unreachable_) return;
  const auto first = static_cast<uint32_t>(operands_.size());
  const auto fold = [&](ValueId p) { // returns the value to test, merged into `slot` if it is not new
    for (auto slot = operands_.begin() + first; slot != operands_.end(); ++slot) {
      const Inst mine = (*this)[p], other = (*this)[*slot];
      if (mine.op != Op::InRange || other.op != Op::InRange || mine.a != other.a) continue;
      // `x >= a AND x < b` arrives as two predicates on x and leaves as one range check.
      const Range m = interval(mine), o = interval(other);
      return *slot = inRange({mine.a}, {std::max(m.lo, o.lo), std::min(m.hi, o.hi)});
    }
    if (range(p) != Range{1, 1}) operands_.push_back(p);
    return p;
  };
  for (ValueId p : predicates) {
    if (range(fold(p)) == Range{0, 0}) {
      operands_.resize(first, ValueId{0});
      unreachable_ = true;
      return;
    }
  }
  if (const auto n = static_cast<uint32_t>(operands_.size()) - first)
    append({.op = Op::Filter, .a = first, .b = n}, {0, 0});
}

void Function::sum(uint32_t stateOffset, ValueId v) {
  if (unreachable_) return;
  append({.op = Op::Sum, .checked = !productFits(range(v).hi, maxRows_), .a = v.index, .b = stateOffset}, {0, kMax});
}

void Function::count(uint32_t stateOffset) {
  if (unreachable_) return;
  append({.op = Op::Count, .b = stateOffset}, {0, kMax});
}

void Function::countUses() {
  for (Inst& i : insts_) i.uses = 0;
  for (size_t n = insts_.size(); n-- > 0;) { // operands always precede their users
    const Inst& i = insts_[n];
    switch (i.op) {
    case Op::Filter:
      for (ValueId v : operands(i)) ++insts_[v.index].uses;
      break;
    case Op::Sum: ++insts_[i.a].uses; break;
    case Op::InRange: insts_[i.a].uses += i.uses; break; // evaluated anew by every filter
    case Op::Mul:
      if (i.uses) {
        ++insts_[i.a].uses;
        ++insts_[i.b].uses;
      }
      break;
    case Op::Const:
    case Op::Load:
    case Op::Count: break;
    }
  }
}

std::string Function::dump() const {
  std::string out;
  for (uint32_t n = 0; n < insts_.size(); ++n) {
    const Inst& i = insts_[n];
    const Range r = ranges_[n];
    switch (i.op) {
    case Op::Const: out += std::format("%{} = const {}", n, r.lo); break;
    case Op::Load: out += std::format("%{} = load.u{} col{}  ; [{}, {}]", n, i.bytes * 8, i.a, r.lo, r.hi); break;
    case Op::InRange: out += std::format("%{} = inrange %{}, {}, {}", n, i.a, interval(i).lo, interval(i).hi); break;
    case Op::Mul: out += std::format("%{} = mul %{}, %{}  ; [{}, {}]", n, i.a, i.b, r.lo, r.hi); break;
    case Op::Filter:
      out += "filter";
      for (ValueId v : operands(i)) out += std::format(" %{}", v.index);
      break;
    case Op::Sum: out += std::format("sum{} [state+{}], %{}", i.checked ? ".checked" : "", i.b, i.a); break;
    case Op::Count: out += std::format("count [state+{}]", i.b); break;
    }
    out += '\n';
  }
  return out;
}

} // namespace umb::ir
