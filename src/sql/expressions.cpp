#include <algorithm>
#include <cstring>

#include "sql/bound.h"

namespace umb::sql {

namespace {
using Kind = Ex::Kind;
using Int = __int128;

int64_t clamp(Int v) { return static_cast<int64_t>(std::clamp<Int>(v, INT64_MIN, INT64_MAX)); }
uint64_t mix(uint64_t hash, uint64_t value) { return ((hash ^ value) * 0x9e3779b97f4a7c15) ^ (hash >> 29); }
uint64_t mix(uint64_t hash, std::string_view bytes) {
  for (char c : bytes) hash = mix(hash, static_cast<uint8_t>(c));
  return hash;
}

bool isNumber(const Ex* e) { return e->kind == Kind::Constant && !e->isNull && e->type.kind == Type::Kind::Decimal; }
bool isKnown(const Ex* e) { return e->kind == Kind::Constant && !e->isNull && e->type.kind != Type::Kind::Double; }
bool isTrue(const Ex* e) { return isKnown(e) && e->value; }
bool isFalse(const Ex* e) { return isKnown(e) && !e->value; }
int64_t powerOfTen(unsigned n) {
  int64_t p = 1;
  while (n--) p *= 10;
  return p;
}
bool equal(const plan::Translation* x, const plan::Translation* y) {
  return x == y || (x && y && x->first == y->first && x->base == y->base && x->largest == y->largest && std::ranges::equal(x->numbers, y->numbers));
}
bool equal(const Ex& x, const Ex& y) {
  return x.kind == y.kind && x.binary == y.binary && x.unary == y.unary && x.function == y.function && x.isNull == y.isNull && x.distinct == y.distinct &&
         x.type == y.type && x.relation == y.relation && x.column == y.column && x.a == y.a && x.b == y.b && x.c == y.c && x.value == y.value && x.block == y.block && equal(x.translation, y.translation) &&
         std::ranges::equal(x.bytes, y.bytes) &&
         (!x.pattern || (x.pattern->test == y.pattern->test && x.pattern->pattern.text() == y.pattern->pattern.text()));
}
} // namespace

const Ex* Expressions::intern(Ex e) {
  uint64_t h = static_cast<uint64_t>(e.kind) << 32 | static_cast<uint64_t>(e.binary) << 24 | static_cast<uint64_t>(e.unary) << 16 | static_cast<uint64_t>(e.function) << 8 | e.isNull << 1 | e.distinct;
  h = mix(h, static_cast<uint64_t>(e.type.kind) << 8 | e.type.scale);
  h = mix(h, uint64_t{e.relation} << 32 | e.column);
  if (e.a) h = mix(h, e.a->number);
  if (e.b) h = mix(h, e.b->number);
  if (e.c) h = mix(h, e.c->number);
  h = mix(h, static_cast<uint64_t>(e.value));
  if (e.translation) h = mix(mix(h, static_cast<uint64_t>(e.translation->base)), e.translation->numbers.size() << 32 | e.translation->largest);
  if (e.pattern) h = mix(h, e.pattern->pattern.text());
  if (!e.bytes.empty()) h = mix(h, std::string_view(reinterpret_cast<const char*>(e.bytes.data()), e.bytes.size()));
  const auto hash = static_cast<uint32_t>(h >> 32) | 1;
  size_t at = hash & (slots_.size() - 1);
  for (; slots_[at].hash; at = (at + 1) & (slots_.size() - 1))
    if (slots_[at].hash == hash && equal(*slots_[at].e, e)) return slots_[at].e;

  for (const Ex* x : {e.a, e.b, e.c})
    if (x) e.uses |= x->uses, e.aggregates |= x->aggregates;
  e.number = count();
  const Ex* made = new (arena_->allocate(sizeof(Ex), alignof(Ex))) Ex(e);
  all_.push_back(made);
  slots_[at] = {hash, made};
  if (all_.size() * 2 > slots_.size()) {
    std::pmr::vector<Entry> larger(slots_.size() * 2, arena_);
    for (const Entry& s : slots_) {
      if (!s.hash) continue;
      size_t to = s.hash & (larger.size() - 1);
      while (larger[to].hash) to = (to + 1) & (larger.size() - 1);
      larger[to] = s;
    }
    slots_.swap(larger);
  }
  return made;
}

const Ex* Expressions::constant(Type type, int64_t value) {
  Ex e{.kind = Kind::Constant, .type = type, .value = value};
  if (type.kind != Type::Kind::Double) e.lo = e.hi = value;
  else e.reals = {std::bit_cast<double>(value), std::bit_cast<double>(value)};
  return intern(e);
}
const Ex* Expressions::null(Type type) { return intern({.kind = Kind::Constant, .nullable = true, .isNull = true, .type = type, .lo = 0, .hi = 0}); }
const Ex* Expressions::column(uint32_t relation, uint32_t column, Type type, bool nullable, int64_t lo, int64_t hi) {
  return intern({.kind = Kind::Column, .nullable = nullable, .type = type, .relation = relation, .column = column, .uses = uint64_t{1} << relation, .lo = lo, .hi = hi});
}

const Ex* Expressions::binary(BinaryOp op, const Ex* a, const Ex* b) {
  Ex e{.kind = Kind::Binary, .binary = op, .nullable = a->nullable || b->nullable, .type = a->type, .a = a, .b = b};
  if (op >= BinaryOp::Less) {
    e.type = typeOf<bool>(), e.lo = 0, e.hi = 1;
    if (op == BinaryOp::And) {
      if (a == b || isTrue(a) || isFalse(b)) return b;
      if (isTrue(b) || isFalse(a)) return a;
    } else if (op == BinaryOp::Or) {
      if (a == b || isFalse(a) || isTrue(b)) return b;
      if (isFalse(b) || isTrue(a)) return a;
    } else if (isKnown(a) && isKnown(b)) {
      return constant(e.type, op == BinaryOp::Less ? a->value < b->value : op == BinaryOp::LessEqual ? a->value <= b->value : (a->value == b->value) == (op == BinaryOp::Equal));
    } else if (!e.nullable && a->type.kind != Type::Kind::Double && a->type.kind != Type::Kind::Text) { // the ranges may tell
      if (op == BinaryOp::Less && a->hi < b->lo) return constant(e.type, 1);
      if (op == BinaryOp::Less && a->lo >= b->hi) return constant(e.type, 0);
      if (op == BinaryOp::LessEqual && a->hi <= b->lo) return constant(e.type, 1);
      if (op == BinaryOp::LessEqual && a->lo > b->hi) return constant(e.type, 0);
    }
    return intern(e);
  }
  if (a->type.kind == Type::Kind::Double) {
    e.nullable |= op == BinaryOp::Div && b->reals.canBeZero();
    e.reals = plan::realsOf(op, a->reals, b->reals);
    return intern(e);
  }
  if (op == BinaryOp::Mul) e.type.scale = static_cast<uint8_t>(a->type.scale + b->type.scale);
  const auto compute = [op](Int x, Int y) { return op == BinaryOp::Add ? x + y : op == BinaryOp::Sub ? x - y : x * y; };
  if (isNumber(a) && isNumber(b)) {
    const Int r = compute(a->value, b->value);
    if (r == clamp(r)) return constant(e.type, static_cast<int64_t>(r)); // else running it says that it does not fit
  }
  const std::array corners = op == BinaryOp::Sub ? std::array{compute(a->lo, b->hi), compute(a->hi, b->lo), compute(a->lo, b->hi), compute(a->hi, b->lo)}
                             : op == BinaryOp::Add ? std::array{compute(a->lo, b->lo), compute(a->hi, b->hi), compute(a->lo, b->lo), compute(a->hi, b->hi)}
                                                   : std::array{compute(a->lo, b->lo), compute(a->lo, b->hi), compute(a->hi, b->lo), compute(a->hi, b->hi)};
  e.lo = clamp(std::ranges::min(corners)), e.hi = clamp(std::ranges::max(corners));
  return intern(e);
}

const Ex* Expressions::unary(UnaryOp op, const Ex* a, uint32_t amount) {
  Ex e{.kind = Kind::Unary, .unary = op, .nullable = a->nullable, .type = a->type, .column = amount, .a = a};
  switch (op) {
  case UnaryOp::Not:
    if (a->kind == Kind::Unary && a->unary == UnaryOp::Not) return a->a;
    if (isKnown(a)) return constant(a->type, !a->value);
    e.lo = 0, e.hi = 1;
    break;
  case UnaryOp::IsNull:
    e.type = typeOf<bool>();
    if (!a->nullable) return constant(e.type, 0);
    if (a->isNull) return constant(e.type, 1);
    e.nullable = false, e.lo = 0, e.hi = 1;
    break;
  case UnaryOp::ToDouble:
    e.type = typeOf<double>();
    if (a->lo != INT64_MIN && a->hi != INT64_MAX) e.reals = plan::realsOf(static_cast<double>(a->lo), static_cast<double>(a->hi), a->type.scale);
    break;
  case UnaryOp::Rescale:
    e.type.scale = static_cast<uint8_t>(a->type.scale + amount);
    e.lo = clamp(Int{a->lo} * powerOfTen(amount)), e.hi = clamp(Int{a->hi} * powerOfTen(amount));
    break;
  case UnaryOp::Year: {
    const auto yearOf = [](int64_t day) {
      const std::chrono::year_month_day date{std::chrono::sys_days{std::chrono::year{1992} / 1 / 1} + std::chrono::days{day}};
      return int64_t{static_cast<int>(date.year())};
    };
    e.type = typeOf<Dec<0>>();
    if (isKnown(a)) return constant(e.type, yearOf(a->value));
    if (a->lo > -700'000 && a->hi < 3'000'000) e.lo = yearOf(a->lo), e.hi = yearOf(a->hi);
    break;
  }
  case UnaryOp::Days:
    e.type = typeOf<Dec<0>>();
    if (isKnown(a)) return constant(e.type, a->value);
    e.lo = a->lo, e.hi = a->hi;
    break;
  case UnaryOp::Floor:
  case UnaryOp::Ceiling:
  case UnaryOp::Round:
    e.type = {.kind = Type::Kind::Decimal, .scale = static_cast<uint8_t>(amount)};
    if (const auto range = plan::wholesOf(op, a->reals, amount)) e.lo = range->first, e.hi = range->second;
    break;
  }
  return intern(e);
}

const Ex* Expressions::choose(const Ex* condition, const Ex* then, const Ex* otherwise) {
  if (isTrue(condition) || then == otherwise) return then;
  if (isFalse(condition) || condition->isNull) return otherwise;
  Ex e{.kind = Kind::Case, .nullable = then->nullable || otherwise->nullable, .type = then->type, .a = condition, .b = then, .c = otherwise};
  e.lo = then->isNull ? otherwise->lo : otherwise->isNull ? then->lo : std::min(then->lo, otherwise->lo);
  e.hi = then->isNull ? otherwise->hi : otherwise->isNull ? then->hi : std::max(then->hi, otherwise->hi);
  e.reals = then->isNull ? otherwise->reals : otherwise->isNull ? then->reals : plan::bothOf(then->reals, otherwise->reals);
  return intern(e);
}

const Ex* Expressions::map(const Ex* value, int64_t first, std::span<const uint8_t> bytes, Type type) {
  Ex e{.kind = Kind::Map, .nullable = value->nullable, .type = type, .a = value, .value = first, .bytes = bytes};
  const auto [lo, hi] = std::ranges::minmax(bytes);
  if (isKnown(value) && value->value >= first && value->value - first < static_cast<int64_t>(bytes.size())) return constant(type, bytes[static_cast<size_t>(value->value - first)]);
  e.lo = lo, e.hi = hi;
  if (lo == hi && !value->nullable) return constant(type, lo);
  return intern(e);
}

const Ex* Expressions::translated(const Ex* value, const plan::Translation* by, Type type) {
  if (value->isNull) return null(type);
  if (isKnown(value)) return constant(type, by->base + by->numbers[static_cast<size_t>(value->value - by->first + 1)]);
  return intern({.kind = Kind::Translated, .nullable = value->nullable, .type = type, .a = value, .translation = by, .lo = by->base, .hi = by->base + by->largest});
}

const Ex* Expressions::test(const Ex* text, TextFilter::Test test, LikePattern pattern) {
  auto* p = new (arena_->allocate(sizeof(plan::TextPattern), alignof(plan::TextPattern))) plan::TextPattern{test, std::move(pattern)};
  const Ex* e = intern({.kind = Kind::Test, .nullable = text->nullable, .type = typeOf<bool>(), .a = text, .pattern = p, .lo = 0, .hi = 1});
  if (e->pattern == p) patterns_.push_back(p);
  else std::destroy_at(p);
  return e;
}

const Ex* Expressions::aggregate(Function function, const Ex* value, bool distinct) {
  Ex e{.kind = Kind::Aggregate, .function = function, .nullable = true, .distinct = distinct, .type = typeOf<Dec<0>>(), .a = value};
  switch (function) {
  case Function::CountRows:
  case Function::Count: e.nullable = false, e.lo = 0; break;
  case Function::Sum:
    e.type = value->type;
    if (value->lo >= 0) e.lo = 0;
    if (value->hi <= 0) e.hi = 0;
    break;
  case Function::Average: e.type = typeOf<double>(); break;
  default: e.type = value->type, e.lo = value->lo, e.hi = value->hi;
  }
  e.aggregates = true;
  return intern(e);
}

const Ex* Expressions::scalar(Block* block) {
  const Ex* value = block->select[0];
  return intern({.kind = Kind::Scalar, .nullable = true, .type = value->type, .block = block, .lo = value->lo, .hi = value->hi});
}

const Ex* Expressions::parameter(uint32_t position, const Slot& slot) {
  const bool says = slot.use == Slot::Use::IsNull || slot.use == Slot::Use::Fits; // something about the value
  Ex e{.kind = Kind::Parameter, .nullable = !says, .type = says ? typeOf<bool>() : slot.type, .column = position, .lo = slot.lo, .hi = slot.hi};
  if (e.type.kind == Type::Kind::Bool) e.lo = 0, e.hi = 1;
  return intern(e);
}

const Ex* Expressions::with(const Ex* e, const Ex* a, const Ex* b, const Ex* c) {
  switch (e->kind) {
  case Kind::Binary: return binary(e->binary, a, b);
  case Kind::Unary: return unary(e->unary, a, e->column);
  case Kind::Case: return choose(a, b, c);
  case Kind::Map: return map(a, e->value, e->bytes, e->type);
  case Kind::Translated: return translated(a, e->translation, e->type);
  case Kind::Test: return test(a, e->pattern->test, e->pattern->pattern);
  case Kind::Aggregate: return aggregate(e->function, a, e->distinct);
  default: return e;
  }
}

const Ex* Expressions::rescale(const Ex* e, unsigned scale) {
  if (e->type.scale == scale) return e;
  if (e->isNull) return null({.kind = Type::Kind::Decimal, .scale = static_cast<uint8_t>(scale)});
  if (isNumber(e)) {
    Int value = e->value;
    for (unsigned s = e->type.scale; s < scale; ++s) value *= 10;
    if (value == clamp(value)) return constant({.kind = Type::Kind::Decimal, .scale = static_cast<uint8_t>(scale)}, static_cast<int64_t>(value));
  }
  return unary(UnaryOp::Rescale, e, scale - e->type.scale);
}

const Ex* Expressions::toDouble(const Ex* e) {
  if (e->type.kind == Type::Kind::Double) return e;
  if (e->isNull) return null(typeOf<double>());
  if (isNumber(e)) return constant(typeOf<double>(), std::bit_cast<int64_t>(static_cast<double>(e->value) / static_cast<double>(powerOfTen(e->type.scale))));
  return unary(UnaryOp::ToDouble, e);
}

} // namespace umb::sql
