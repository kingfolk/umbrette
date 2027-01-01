#include "umb/plan.h"

#include <algorithm>

namespace umb::plan {

namespace {
/// Plans are small, and comparing with everything that is there is then faster than hashing.
template <class Id, class T>
Id addOnce(std::pmr::vector<T>& all, const T& item) {
  const auto found = std::ranges::find(all, item);
  const auto position = static_cast<uint32_t>(found - all.begin());
  if (found == all.end()) all.push_back(item);
  return {position};
}
template <class T>
List<T> append(std::pmr::vector<T>& lists, std::span<const T> items) {
  const auto first = static_cast<uint32_t>(lists.size());
  lists.insert(lists.end(), items.begin(), items.end());
  return {first, static_cast<uint32_t>(items.size())};
}
} // namespace

Plan::Plan(std::pmr::memory_resource* memory)
    : nodes(memory), exprs(memory), columns(memory), exprLists(memory), columnLists(memory), sortKeys(memory), bytes(memory), patterns(memory) {
  nodes.reserve(16);
  exprs.reserve(32);
  columns.reserve(32);
  exprLists.reserve(16);
  columnLists.reserve(16);
}

NodeId Plan::add(const Node& node) {
  nodes.push_back(node);
  return {static_cast<uint32_t>(nodes.size() - 1)};
}
ExprId Plan::add(const Expr& expr) { return addOnce<ExprId>(exprs, expr); }
ColumnId Plan::add(const Column& column) { return addOnce<ColumnId>(columns, column); }
List<ExprId> Plan::list(std::span<const ExprId> items) { return append(exprLists, items); }
List<ColumnId> Plan::list(std::span<const ColumnId> items) { return append(columnLists, items); }
List<SortKey> Plan::list(std::span<const SortKey> items) { return append(sortKeys, items); }
List<uint8_t> Plan::list(std::span<const uint8_t> items) { return append(bytes, items); }
uint32_t Plan::add(const TextPattern& pattern) {
  patterns.push_back(pattern);
  return static_cast<uint32_t>(patterns.size() - 1);
}

} // namespace umb::plan
