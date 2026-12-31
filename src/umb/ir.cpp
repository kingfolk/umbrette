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
uint16_t fieldOffset(uint32_t offset) {
  if (offset >= 1u << 15) throw CompileError("field offset is too large");
  return static_cast<uint16_t>(offset);
}
} // namespace

ValueId Function::append(Inst inst, Range range) {
  insts_.push_back(inst);
  ranges_.push_back(range);
  return {static_cast<uint32_t>(insts_.size() - 1)};
}

ValueId Function::constant(uint64_t v) { return append({.op = Op::Const}, {v, v}); }

ValueId Function::load(uint32_t column, uint8_t bytes, Range range, uint32_t offset) {
  if (range.isPoint()) return constant(range.lo);
  for (uint32_t i = 0; i < insts_.size(); ++i) // a pipeline reads a handful of columns
    if (insts_[i].op == Op::Load && insts_[i].a == column && insts_[i].offset == offset) return {i};
  return append({.op = Op::Load, .bytes = bytes, .offset = fieldOffset(offset), .a = column}, range);
}

ValueId Function::inRange(ValueId v, Range interval) {
  const Range r = range(v);
  const Range clipped{std::max(interval.lo, r.lo), std::min(interval.hi, r.hi)};
  if (interval.isEmpty() || clipped.isEmpty()) return constant(0);
  if (clipped == r) return constant(1);
  intervals_.push_back(clipped);
  return append({.op = Op::InRange, .a = v.index, .b = static_cast<uint32_t>(intervals_.size() - 1)}, {0, 1});
}

ValueId Function::add(ValueId a, ValueId b) {
  if (range(a).isPoint()) std::swap(a, b);
  const Range x = range(a), y = range(b);
  if (x.hi > kMax - y.hi) throw CompileError("sum may exceed 64 bits");
  const Range r{x.lo + y.lo, x.hi + y.hi};
  if (r.isPoint()) return constant(r.lo);
  return append({.op = Op::Add, .a = a.index, .b = b.index}, r);
}

ValueId Function::sub(ValueId a, ValueId b) {
  const Range x = range(a), y = range(b);
  if (x.lo < y.hi) throw CompileError("difference may be negative");
  const Range r{x.lo - y.hi, x.hi - y.lo};
  if (r.isPoint()) return constant(r.lo);
  return append({.op = Op::Sub, .a = a.index, .b = b.index}, r);
}

ValueId Function::mul(ValueId a, ValueId b) {
  const Range x = range(a), y = range(b);
  if (!productFits(x.hi, y.hi)) throw CompileError("product may exceed 64 bits");
  const Range r{x.lo * y.lo, x.hi * y.hi};
  if (r.isPoint()) return constant(r.lo);
  return append({.op = Op::Mul, .a = a.index, .b = b.index}, r);
}

ValueId Function::element(ValueId index, uint32_t stateOffset, uint32_t stride, uint64_t count) {
  const Range r = range(index);
  if (r.hi - r.lo >= count) throw CompileError("index may lie outside the array");
  // The bias goes into the base address, so no instruction has to subtract it.
  const __int128 base = static_cast<__int128>(stateOffset) - static_cast<__int128>(r.lo) * stride;
  if (base < INT32_MIN || base > INT32_MAX) throw CompileError("array base is too far from the state");
  return append({.op = Op::Element, .offset = fieldOffset(stride), .a = index.index,
                 .b = static_cast<uint32_t>(static_cast<int32_t>(base))}, {0, kMax});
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

void Function::addTable(Table table) {
  for (const Table& t : tables_) {
    if (t.stateOffset != table.stateOffset) continue;
    if (t.entryBytes || table.entryBytes) throw CompileError("a pipeline that fills a hash table cannot use it again");
    return;
  }
  tables_.push_back(table);
}

ValueId Function::lookup(uint32_t tableOffset, ValueId key) {
  if (range(key).hi > UINT32_MAX) throw CompileError("join keys have 32 bits");
  addTable({tableOffset, 0});
  if (unreachable_) return constant(0); // whatever uses it is dropped as well
  return append({.op = Op::Lookup, .a = key.index, .b = tableOffset}, {0, kMax});
}

ValueId Function::insert(uint32_t tableOffset, uint32_t entryBytes) {
  addTable({tableOffset, entryBytes});
  if (unreachable_) return constant(0);
  return append({.op = Op::Insert, .offset = fieldOffset(entryBytes), .b = tableOffset}, {0, kMax});
}

void Function::store(ValueId address, uint32_t offset, uint8_t bytes, ValueId v) {
  if (bytes < 8 && range(v).hi >> 8 * bytes) throw CompileError("value may not fit the field");
  if (unreachable_) return;
  append({.op = Op::Store, .bytes = bytes, .offset = fieldOffset(offset), .a = v.index, .b = address.index}, {0, kMax});
}

void Function::sum(ValueId target, uint32_t offset, ValueId v) {
  if (unreachable_) return;
  append({.op = Op::Sum, .checked = !productFits(range(v).hi, maxRows_), .offset = fieldOffset(offset), .a = v.index,
          .b = target.index}, {0, kMax});
}

void Function::count(ValueId target, uint32_t offset) {
  if (unreachable_) return;
  append({.op = Op::Count, .offset = fieldOffset(offset), .b = target.index}, {0, kMax});
}

void Function::countUses() {
  for (Inst& i : insts_) i.uses = 0;
  for (size_t n = insts_.size(); n-- > 0;) { // operands always precede their users
    const Inst& i = insts_[n];
    switch (i.op) {
    case Op::Filter:
      for (ValueId v : operands(i)) ++insts_[v.index].uses;
      break;
    case Op::Lookup: ++insts_[i.a].uses; break;
    case Op::Store:
      ++insts_[i.a].uses;
      ++insts_[i.b].uses;
      break;
    case Op::Sum:
      ++insts_[i.a].uses;
      [[fallthrough]];
    case Op::Count:
      if (i.b != kState) ++insts_[i.b].uses;
      break;
    case Op::InRange: insts_[i.a].uses += i.uses; break; // evaluated anew by every filter
    case Op::Add:
    case Op::Sub:
    case Op::Mul:
      if (i.uses) {
        ++insts_[i.a].uses;
        ++insts_[i.b].uses;
      }
      break;
    case Op::Element:
      if (i.uses) ++insts_[i.a].uses;
      break;
    case Op::Const:
    case Op::Load:
    case Op::Insert: break;
    }
  }
}

std::string Function::dump() const {
  std::string out;
  const auto target = [](const Inst& i) {
    return i.b == kState ? std::format("[state+{}]", unsigned{i.offset}) : std::format("[%{}+{}]", i.b, unsigned{i.offset});
  };
  for (uint32_t n = 0; n < insts_.size(); ++n) {
    const Inst& i = insts_[n];
    const Range r = ranges_[n];
    switch (i.op) {
    case Op::Const: out += std::format("%{} = const {}", n, r.lo); break;
    case Op::Load:
      out += std::format("%{} = load.u{} col{}", n, i.bytes * 8, i.a);
      out += i.bytes == 8 ? std::format("+{}", unsigned{i.offset}) : std::format("  ; [{}, {}]", r.lo, r.hi);
      break;
    case Op::InRange: out += std::format("%{} = inrange %{}, {}, {}", n, i.a, interval(i).lo, interval(i).hi); break;
    case Op::Add: out += std::format("%{} = add %{}, %{}  ; [{}, {}]", n, i.a, i.b, r.lo, r.hi); break;
    case Op::Sub: out += std::format("%{} = sub %{}, %{}  ; [{}, {}]", n, i.a, i.b, r.lo, r.hi); break;
    case Op::Element: out += std::format("%{} = state{:+} + %{} * {}", n, static_cast<int32_t>(i.b), i.a, unsigned{i.offset}); break;
    case Op::Mul: out += std::format("%{} = mul %{}, %{}  ; [{}, {}]", n, i.a, i.b, r.lo, r.hi); break;
    case Op::Filter:
      out += "filter";
      for (ValueId v : operands(i)) out += std::format(" %{}", v.index);
      break;
    case Op::Lookup: out += std::format("%{} = lookup [state+{}], %{}", n, i.b, i.a); break;
    case Op::Insert: out += std::format("%{} = insert [state+{}], {} bytes", n, i.b, unsigned{i.offset}); break;
    case Op::Store: out += std::format("store.u{} {}, %{}", i.bytes * 8, target(i), i.a); break;
    case Op::Sum: out += std::format("sum{} {}, %{}", i.checked ? ".checked" : "", target(i), i.a); break;
    case Op::Count: out += std::format("count {}", target(i)); break;
    }
    out += '\n';
  }
  return out;
}

} // namespace umb::ir
