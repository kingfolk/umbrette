#include "umb/plan.h"

#include <algorithm>
#include <bit>

namespace umb::plan {

namespace {
uint64_t mix(uint64_t hash, uint64_t value) { return (hash ^ value) * 0x9e3779b97f4a7c15; }
template <class T>
uint64_t mix(uint64_t hash, List<T> list) { return mix(hash, uint64_t{list.first} << 32 | list.count); }

/// Equal ones have equal hashes. The others mostly do not, whatever they have in common.
uint64_t hashOf(const Expr& expr) {
  const uint64_t h = expr.index() + 1;
  switch (expr.index()) {
  case 0: {
    const auto& c = *std::get_if<Constant>(&expr);
    return mix(mix(h, c.raw[0]), c.raw[1] ^ static_cast<uint64_t>(c.type.kind) << 8 ^ uint64_t{c.type.scale} << 16 ^ c.null);
  }
  case 1: return mix(h, std::get_if<ColumnRef>(&expr)->column.index);
  case 2: {
    const auto& b = *std::get_if<Binary>(&expr);
    return mix(h + (static_cast<uint64_t>(b.op) << 8), uint64_t{b.a.index} << 32 | b.b.index);
  }
  case 3: {
    const auto& u = *std::get_if<Unary>(&expr);
    return mix(h + (static_cast<uint64_t>(u.op) << 8), uint64_t{u.a.index} << 32 | u.amount);
  }
  case 4: {
    const auto& c = *std::get_if<Case>(&expr);
    return mix(mix(h, c.condition.index), uint64_t{c.then.index} << 32 | c.otherwise.index);
  }
  case 5: {
    const auto& m = *std::get_if<Mapped>(&expr);
    return mix(mix(h, m.value.index), m.bytes);
  }
  case 6: {
    const auto& t = *std::get_if<TextTest>(&expr);
    return mix(h, uint64_t{t.column.index} << 32 | t.pattern);
  }
  case 7: return mix(h, std::get_if<Scalar>(&expr)->column.index);
  default: return mix(h, std::get_if<Parameter>(&expr)->index);
  }
}
uint64_t hashOf(const Column& column) {
  const uint64_t h = mix(column.value.index() + 1, column.node.index);
  switch (column.value.index()) {
  case 0: return mix(h, std::get_if<TableColumn>(&column.value)->index);
  case 1: return mix(h, std::get_if<Computed>(&column.value)->value.index);
  case 2: return mix(h, std::get_if<FromEntry>(&column.value)->kept.index);
  case 3: return mix(h, std::get_if<GroupKey>(&column.value)->index);
  case 4: {
    const auto& a = *std::get_if<Aggregated>(&column.value);
    return mix(h, static_cast<uint64_t>(a.function) << 32 | a.argument.index);
  }
  default: return h;
  }
}

/// Most plans are small, and then looking at the hashes of all that is there is faster than a table.
template <class Id, class T>
Id addOnce(std::pmr::vector<T>& all, Plan::Known& known, const T& item) {
  constexpr uint32_t kFew = 48;
  auto& [hashes, slots] = known;
  const auto hash = static_cast<uint32_t>(hashOf(item) >> 32);
  const auto n = static_cast<uint32_t>(hashes.size());
  size_t at = 0;
  if (slots.empty()) {
    for (uint32_t i = 0; i < n; ++i)
      if (hashes[i] == hash && all[i] == item) return {i};
  } else {
    for (at = hash & (slots.size() - 1); slots[at]; at = (at + 1) & (slots.size() - 1))
      if (const uint32_t i = slots[at] - 1; hashes[i] == hash && all[i] == item) return {i};
  }
  all.push_back(item);
  hashes.push_back(hash);
  if (n < kFew) return {n};
  if (2 * hashes.size() <= slots.size()) {
    slots[at] = n + 1;
    return {n};
  }
  slots.assign(8 * std::bit_ceil(hashes.size()), 0);
  for (uint32_t i = 0; i <= n; ++i) {
    for (at = hashes[i] & (slots.size() - 1); slots[at];) at = (at + 1) & (slots.size() - 1);
    slots[at] = i + 1;
  }
  return {n};
}
template <class T>
List<T> append(std::pmr::vector<T>& lists, std::span<const T> items) {
  const auto first = static_cast<uint32_t>(lists.size());
  lists.insert(lists.end(), items.begin(), items.end());
  return {first, static_cast<uint32_t>(items.size())};
}
} // namespace

Plan::Plan(std::pmr::memory_resource* memory)
    : nodes(memory), exprs(memory), columns(memory), exprLists(memory), columnLists(memory), sortKeys(memory), bytes(memory), patterns(memory), knownExprs_(memory), knownColumns_(memory) {
  nodes.reserve(16);
  exprs.reserve(32);
  columns.reserve(32);
  knownExprs_.hashes.reserve(32);
  knownColumns_.hashes.reserve(32);
  exprLists.reserve(16);
  columnLists.reserve(16);
}

NodeId Plan::add(const Node& node) {
  nodes.push_back(node);
  return {static_cast<uint32_t>(nodes.size() - 1)};
}
ExprId Plan::add(const Expr& expr) { return addOnce<ExprId>(exprs, knownExprs_, expr); }
ColumnId Plan::add(const Column& column) { return addOnce<ColumnId>(columns, knownColumns_, column); }
List<ExprId> Plan::list(std::span<const ExprId> items) { return append(exprLists, items); }
List<ColumnId> Plan::list(std::span<const ColumnId> items) { return append(columnLists, items); }
List<SortKey> Plan::list(std::span<const SortKey> items) { return append(sortKeys, items); }
List<uint8_t> Plan::list(std::span<const uint8_t> items) { return append(bytes, items); }
uint32_t Plan::add(const TextPattern& pattern) {
  patterns.push_back(pattern);
  return static_cast<uint32_t>(patterns.size() - 1);
}

} // namespace umb::plan
