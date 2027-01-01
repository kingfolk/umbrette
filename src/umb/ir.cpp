#include "umb/ir.h"

#include <algorithm>
#include <format>
#include <limits>
#include <utility>

#include "umb/dense_table.h"
#include "umb/hash_table.h"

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

Range sumOf(Range x, Range y) {
  if (x.hi > kMax - y.hi) throw CompileError("sum may exceed 64 bits");
  return {x.lo + y.lo, x.hi + y.hi};
}
Range differenceOf(Range x, Range y) {
  if (x.lo < y.hi) throw CompileError("difference may be negative");
  return {x.lo - y.hi, x.hi - y.lo};
}
Range productOf(Range x, Range y) {
  if (!productFits(x.hi, y.hi)) throw CompileError("product may exceed 64 bits");
  return {x.lo * y.lo, x.hi * y.hi};
}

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

ValueId Function::textByte(uint32_t column, uint32_t position) {
  return append({.op = Op::Byte, .offset = fieldOffset(position), .a = column}, {0, UINT8_MAX});
}

ValueId Function::rowId() { return append({.op = Op::RowId}, {0, maxRows_ ? maxRows_ - 1 : 0}); }

ValueId Function::inRange(ValueId v, Range interval) {
  const Range r = range(v);
  const Range clipped{std::max(interval.lo, r.lo), std::min(interval.hi, r.hi)};
  if (interval.isEmpty() || clipped.isEmpty()) return constant(0);
  if (clipped == r) return constant(1);
  intervals_.push_back(clipped);
  return append({.op = Op::InRange, .a = v.index, .b = static_cast<uint32_t>(intervals_.size() - 1)}, {0, 1});
}

ValueId Function::compare(Relation relation, ValueId a, ValueId b) {
  const Range x = range(a), y = range(b);
  const auto decided = [&](bool holds) { return constant(holds); };
  switch (relation) {
  case Relation::Less:
    if (x.hi < y.lo) return decided(true);
    if (x.lo >= y.hi) return decided(false);
    if (y.isPoint()) return inRange(a, {0, y.lo - 1}); // not zero, else the last test would have held
    if (x.isPoint()) return inRange(b, {x.lo + 1, kMax});
    break;
  case Relation::LessEqual:
    if (x.hi <= y.lo) return decided(true);
    if (x.lo > y.hi) return decided(false);
    if (y.isPoint()) return inRange(a, {0, y.lo});
    if (x.isPoint()) return inRange(b, {x.lo, kMax});
    break;
  case Relation::Equal:
  case Relation::NotEqual:
    if (x.hi < y.lo || y.hi < x.lo) return decided(relation == Relation::NotEqual);
    if (x.isPoint() && x == y) return decided(relation == Relation::Equal);
    if (relation == Relation::NotEqual) break;
    if (y.isPoint()) return inRange(a, y);
    if (x.isPoint()) return inRange(b, x);
    break;
  }
  return append({.op = Op::Compare, .bytes = static_cast<uint8_t>(relation), .a = a.index, .b = b.index}, {0, 1});
}

ValueId Function::add(ValueId a, ValueId b) {
  if (range(a).isPoint()) std::swap(a, b);
  const Range r = sumOf(range(a), range(b));
  if (r.isPoint()) return constant(r.lo);
  return append({.op = Op::Add, .a = a.index, .b = b.index}, r);
}

ValueId Function::sub(ValueId a, ValueId b) {
  const Range r = differenceOf(range(a), range(b));
  if (r.isPoint()) return constant(r.lo);
  return append({.op = Op::Sub, .a = a.index, .b = b.index}, r);
}

ValueId Function::mul(ValueId a, ValueId b) {
  if (range(a).isPoint()) std::swap(a, b);
  const Range r = productOf(range(a), range(b));
  if (r.isPoint()) return constant(r.lo);
  return append({.op = Op::Mul, .a = a.index, .b = b.index}, r);
}

ValueId Function::map(ValueId v, std::span<const uint8_t> table) {
  const Range r = range(v);
  if (r.hi - r.lo >= table.size()) throw CompileError("value may lie outside the map");
  if (r.isPoint()) return constant(table[0]);
  table = table.first(r.hi - r.lo + 1);
  const auto [lo, hi] = std::ranges::minmax(table);
  if (lo == hi) return constant(lo);
  const auto position = static_cast<uint32_t>(mapBytes_.size());
  mapBytes_.insert(mapBytes_.end(), table.begin(), table.end());
  return append({.op = Op::Map, .a = v.index, .b = position}, {lo, hi});
}

ValueId Function::element(ValueId index, uint32_t stateOffset, uint32_t stride, uint64_t count) {
  const Range r = range(index);
  if (r.hi - r.lo >= count) throw CompileError("index may lie outside the array");
  auto array = std::ranges::find(arrays_, stateOffset, &Array::stateOffset);
  if (array == arrays_.end()) {
    const uint64_t alignment = std::min<uint64_t>(stride & -stride, kCacheLine); // what the C++ type can have at most
    const uint64_t begin = (arrayBytes_ + alignment - 1) / alignment * alignment;
    if (count > (INT32_MAX - kHeadBytes - begin) / stride) throw CompileError("arrays of the pipeline are too large");
    arrayBytes_ = static_cast<uint32_t>(begin + count * stride);
    array = arrays_.insert(array, {stateOffset, static_cast<uint32_t>(kHeadBytes + begin), static_cast<uint32_t>(count)});
  }
  // The bias goes into the base address, so no instruction has to subtract it.
  const __int128 base = static_cast<__int128>(array->frameOffset) - static_cast<__int128>(r.lo) * stride;
  if (base < INT32_MIN) throw CompileError("array base is too far from the frame");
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

void Function::like(uint32_t column, const LikePattern& pattern, bool wanted) {
  if (text_) throw CompileError("a pipeline can filter one text column");
  if (unreachable_) return;
  if (std::ranges::any_of(insts_, [](const Inst& i) { return i.op > Op::Filter; }))
    throw CompileError("a text filter has to come first");
  text_ = {column, wanted, pattern};
}

uint32_t Function::allocate(uint32_t bytes) {
  if (bytes > kHeadBytes - headBytes_) throw CompileError("pipeline uses too many tables and sums");
  return std::exchange(headBytes_, headBytes_ + bytes);
}

uint32_t Function::addTable(Table table) {
  for (const Table& t : tables_) {
    if (t.stateOffset != table.stateOffset) continue;
    if (!t.dense && (t.entryBytes || table.entryBytes)) throw CompileError("a pipeline that fills a hash table cannot use it again");
    return t.frameOffset;
  }
  table.frameOffset = allocate(table.dense ? sizeof(DenseAccess) : sizeof(HashTableAccess));
  tables_.push_back(table);
  return table.frameOffset;
}

ValueId Function::lookup(uint32_t tableOffset, uint32_t entryBytes, ValueId key, uint8_t keyBytes) {
  if (keyBytes == 4 && range(key).hi > UINT32_MAX) throw CompileError("the keys of this table have 32 bits");
  const uint32_t access = addTable({.stateOffset = tableOffset});
  if (unreachable_) return constant(0); // whatever uses it is dropped as well
  return append({.op = Op::Lookup, .bytes = keyBytes, .offset = fieldOffset(entryBytes), .a = key.index, .b = access}, {0, kMax});
}

ValueId Function::at(uint32_t tableOffset, uint32_t entryBytes, ValueId key, bool own) {
  const uint32_t access = addTable({.stateOffset = tableOffset, .entryBytes = entryBytes, .dense = true});
  if (unreachable_) return constant(0);
  return append({.op = Op::At, .bytes = own, .offset = fieldOffset(entryBytes), .a = key.index, .b = access}, {0, kMax});
}

ValueId Function::insert(uint32_t tableOffset, uint32_t entryBytes, uint8_t keyBytes, bool merged) {
  const uint32_t access = addTable({.stateOffset = tableOffset, .entryBytes = entryBytes, .merged = merged});
  if (unreachable_) return constant(0);
  return append({.op = Op::Insert, .bytes = keyBytes, .offset = fieldOffset(entryBytes), .b = access}, {0, kMax});
}

bool Function::sameTable(uint32_t address, uint32_t other) const {
  const Inst &x = insts_[address], &y = insts_[other];
  return x.op >= Op::Lookup && x.op == y.op && x.b == y.b;
}

ValueId Function::field(ValueId address, uint32_t offset, uint8_t bytes, Range range) {
  if (unreachable_) return constant(range.lo);
  for (const Inst& i : insts_)
    if (i.op >= Op::Sum && i.b != kFrame && i.offset == offset && sameTable(i.b, address.index))
      throw CompileError("a pipeline cannot read a field that it aggregates");
  return append({.op = Op::Field, .bytes = bytes, .offset = fieldOffset(offset), .a = address.index}, range);
}

uint32_t Function::merge(uint32_t stateOffset, const Aggregation& kind) {
  for (const Merge& m : merges_)
    if (!m.cells.stride && stateOffset - m.stateOffset < m.cells.bytes) return m.frameOffset + (stateOffset - m.stateOffset);
  const uint32_t frameOffset = allocate(sizeof(uint64_t));
  merge({frameOffset, stateOffset, {sizeof(uint64_t), 0, 1}, &kind});
  return frameOffset;
}

void Function::merge(Merge field) {
  for (size_t i = 0; i < merges_.size();) {
    Merge& m = merges_[i];
    const uint32_t ahead = field.frameOffset - m.frameOffset; // and the same in the state, if they belong together
    if (m.kind != field.kind || ahead != field.stateOffset - m.stateOffset || m.cells.stride != field.cells.stride || m.cells.count != field.cells.count) {
      ++i;
    } else if (ahead < m.cells.bytes) {
      return;
    } else if (ahead == m.cells.bytes || ahead == -field.cells.bytes) { // one begins where the other ends
      if (ahead == m.cells.bytes) field.frameOffset = m.frameOffset, field.stateOffset = m.stateOffset;
      field.cells.bytes += m.cells.bytes;
      m = merges_.back();
      merges_.pop_back();
    } else {
      ++i;
    }
  }
  merges_.push_back(field);
}

/// Appends an instruction that changes a field together with other workers.
void Function::accumulate(Inst inst, const Aggregation& kind) {
  if (unreachable_) return;
  if (inst.b != kFrame) {
    const Inst& address = insts_[inst.b];
    if (address.op == Op::Lookup || address.op == Op::At) {
      const uint32_t bytes = inst.bytes ? inst.bytes : sizeof(uint64_t);
      if (inst.offset % bytes || address.offset % bytes) throw CompileError("an atomic update needs an aligned field");
    }
    for (const Inst& i : insts_)
      if (i.op == Op::Field && i.offset == inst.offset && sameTable(i.a, inst.b))
        throw CompileError("a pipeline cannot read a field that it aggregates");
  }
  append(inst, {0, kMax});
  if (inst.b == kFrame) return;
  const Inst& address = insts_[inst.b];
  if (isOwnSum(inst)) {
    const Table& table = *std::ranges::find(tables_, address.b, &Table::frameOffset);
    ownSums_.push_back({table.stateOffset, address.offset, inst.offset, static_cast<uint8_t>(inst.op == Op::Count ? 1 : 8)});
  } else if (address.op == Op::Element) {
    const Array& array = *std::ranges::find(arrays_, targetOf(inst), &Array::frameOffset);
    merge({array.frameOffset + inst.offset, array.stateOffset + inst.offset, {sizeof(uint64_t), address.offset, array.count}, &kind});
  }
}

void Function::store(ValueId address, uint32_t offset, uint8_t bytes, ValueId v) {
  if (bytes < 8 && range(v).hi >> 8 * bytes) throw CompileError("value may not fit the field");
  if (unreachable_) return;
  append({.op = Op::Store, .bytes = bytes, .offset = fieldOffset(offset), .a = v.index, .b = address.index}, {0, kMax});
}

void Function::sum(ValueId target, uint32_t offset, ValueId v, const Aggregation& kind) {
  if (unreachable_) return;
  if (target.index == kFrame) offset = merge(offset, kind);
  accumulate({.op = Op::Sum, .offset = fieldOffset(offset), .a = v.index, .b = target.index}, kind);
}

void Function::count(ValueId target, uint32_t offset, const Aggregation& kind) {
  if (unreachable_) return;
  if (target.index == kFrame) offset = merge(offset, kind);
  accumulate({.op = Op::Count, .offset = fieldOffset(offset), .b = target.index}, kind);
}

void Function::extreme(Op op, ValueId address, uint32_t offset, uint8_t bytes, ValueId v) {
  if (unreachable_) return;
  if (const Op from = (*this)[address].op; from != Op::Lookup && from != Op::At)
    throw CompileError("minimum and maximum need an entry that exists already");
  if (bytes < 4 || (bytes == 4 && range(v).hi > UINT32_MAX)) throw CompileError("value may not fit the field");
  accumulate({.op = op, .bytes = bytes, .offset = fieldOffset(offset), .a = v.index, .b = address.index}, kAddition);
}

uint32_t Function::targetOf(const Inst& i) const {
  if (i.b == kFrame) return kFrame;
  const Inst& address = insts_[i.b];
  if (address.op != Op::Element) return address.b;
  // `element` has moved the base by the smallest index. Two ways to index the same array can differ in that.
  return static_cast<uint32_t>(static_cast<int32_t>(address.b) + static_cast<int64_t>(range({address.a}).lo) * address.offset);
}

void Function::boundSums(const SumBounds& earlier) {
  using Bound = unsigned __int128; // wide enough for more terms than a pipeline can have, each at most 2^64
  const auto product = [](uint64_t a, uint64_t b) { return std::min(Bound{a} * b, Bound{kMax} + 1); };
  // The most by which all rows together raise the field. A row changes one entry of a table: keys are unique where
  // entries are looked up. If a join ever passes on several matches, their number has to go in here.
  const auto raises = [&](const Inst& i) -> Bound {
    switch (i.op) {
    case Op::Sum: return product(range({i.a}).hi, maxRows_);
    case Op::Count: return maxRows_;
    case Op::Store:
    case Op::Max: // These replace the value, if need be a smaller one. But merging adds up what new entries hold.
      if (i.bytes < 8) return 0;
      if (insts_[i.b].op != Op::Insert) return range({i.a}).hi;
      return i.offset == offsetof(EntryHeader, key) ? 0 : product(range({i.a}).hi, maxRows_); // nobody adds to a key
    default: return 0;
    }
  };

  Bound all = 0, allBefore = 0;
  for (const Inst& i : insts_) all += raises(i);
  for (const Table& t : tables_) allBefore += earlier.of(t.stateOffset);
  const bool allFit = allBefore + all <= kMax; // nearly always, and then there is no need to look at each field
  for (Inst& i : insts_) {
    if (!raises(i)) continue;
    const uint32_t target = targetOf(i);
    Bound field = allFit ? all : 0;
    if (!allFit)
      for (const Inst& other : insts_)
        if (raises(other) && targetOf(other) == target && other.offset == i.offset) field += raises(other);

    const auto table = std::ranges::find(tables_, target, &Table::frameOffset); // none for the frame and its arrays
    const Bound before = table == tables_.end() ? 0 : earlier.of(table->stateOffset);
    const bool adds = i.op == Op::Sum || i.op == Op::Count;
    if (adds) i.checked = !allFit && before + field > kMax;
    if (table == tables_.end()) continue;
    if (i.checked && table->merged) throw CompileError("sums of entries that are merged have to fit 64 bits");
    table->added = std::max(table->added, static_cast<uint64_t>(std::min(field, Bound{kMax})));
    if (adds && !i.checked) table->room = std::min(table->room, static_cast<uint64_t>(kMax - field));
  }
}

void SumBounds::add(std::span<const Table> tables) {
  for (const Table& t : tables) {
    if (!t.added) continue;
    const auto known = std::ranges::find(bounds_, t.stateOffset, &Bound::stateOffset);
    if (known == bounds_.end()) bounds_.push_back({t.stateOffset, t.added});
    else known->largest = addSaturating(known->largest, t.added);
  }
}

void Function::countUses() {
  for (Inst& i : insts_) i.uses = 0;
  for (size_t n = insts_.size(); n-- > 0;) { // operands always precede their users
    const Inst& i = insts_[n];
    switch (i.op) {
    case Op::Filter:
      for (ValueId v : operands(i)) ++insts_[v.index].uses;
      break;
    case Op::Lookup:
    case Op::At: ++insts_[i.a].uses; break;
    case Op::Min:
    case Op::Max:
    case Op::Store:
      ++insts_[i.a].uses;
      ++insts_[i.b].uses;
      break;
    case Op::Sum:
      ++insts_[i.a].uses;
      [[fallthrough]];
    case Op::Count:
      if (i.b != kFrame) ++insts_[i.b].uses;
      break;
    case Op::InRange: insts_[i.a].uses += i.uses; break; // evaluated anew by every filter
    case Op::Compare:
      insts_[i.a].uses += i.uses;
      insts_[i.b].uses += i.uses;
      break;
    case Op::Add:
    case Op::Sub:
    case Op::Mul:
      if (i.uses) {
        ++insts_[i.a].uses;
        ++insts_[i.b].uses;
      }
      break;
    case Op::Map:
    case Op::Field:
    case Op::Element:
      if (i.uses) ++insts_[i.a].uses;
      break;
    case Op::Const:
    case Op::Load:
    case Op::Byte:
    case Op::RowId:
    case Op::Insert: break;
    }
  }
}

std::string Function::dump() const {
  std::string out;
  if (text_) out += std::format("{} col{} for text\n", text_->wanted ? "like" : "not like", text_->column);
  const auto target = [](const Inst& i) {
    return i.b == kFrame ? std::format("[frame+{}]", unsigned{i.offset}) : std::format("[%{}+{}]", i.b, unsigned{i.offset});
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
    case Op::Byte: out += std::format("%{} = byte {} of col{}", n, unsigned{i.offset}, i.a); break;
    case Op::RowId: out += std::format("%{} = row", n); break;
    case Op::Compare: {
      constexpr std::string_view kSymbols[]{"<", "<=", "==", "!="};
      out += std::format("%{} = %{} {} %{}", n, i.a, kSymbols[i.bytes], i.b);
      break;
    }
    case Op::Map: out += std::format("%{} = map+{}[%{} - {}]  ; [{}, {}]", n, i.b, i.a, range({i.a}).lo, r.lo, r.hi); break;
    case Op::InRange: out += std::format("%{} = inrange %{}, {}, {}", n, i.a, interval(i).lo, interval(i).hi); break;
    case Op::Add: out += std::format("%{} = add %{}, %{}  ; [{}, {}]", n, i.a, i.b, r.lo, r.hi); break;
    case Op::Sub: out += std::format("%{} = sub %{}, %{}  ; [{}, {}]", n, i.a, i.b, r.lo, r.hi); break;
    case Op::Element: out += std::format("%{} = frame{:+} + %{} * {}", n, static_cast<int32_t>(i.b), i.a, unsigned{i.offset}); break;
    case Op::Mul: out += std::format("%{} = mul %{}, %{}  ; [{}, {}]", n, i.a, i.b, r.lo, r.hi); break;
    case Op::Filter:
      out += "filter";
      for (ValueId v : operands(i)) out += std::format(" %{}", v.index);
      break;
    case Op::Lookup: out += std::format("%{} = lookup [frame+{}], %{}", n, i.b, i.a); break;
    case Op::At:
      out += std::format("%{} = [frame+{}] + %{} * {}{}", n, i.b, i.a, unsigned{i.offset}, i.bytes ? "  ; own sums" : "");
      break;
    case Op::Field: out += std::format("%{} = field.u{} [%{}+{}]", n, i.bytes * 8, i.a, unsigned{i.offset}); break;
    case Op::Insert: out += std::format("%{} = insert [frame+{}], {} bytes", n, i.b, unsigned{i.offset}); break;
    case Op::Store: out += std::format("store.u{} {}, %{}", i.bytes * 8, target(i), i.a); break;
    case Op::Sum: out += std::format("sum{} {}, %{}", i.checked ? ".checked" : "", target(i), i.a); break;
    case Op::Count: out += std::format("count{} {}", i.checked ? ".checked" : "", target(i)); break;
    case Op::Min: out += std::format("min.u{} {}, %{}", i.bytes * 8, target(i), i.a); break;
    case Op::Max: out += std::format("max.u{} {}, %{}", i.bytes * 8, target(i), i.a); break;
    }
    out += '\n';
  }
  return out;
}

} // namespace umb::ir
