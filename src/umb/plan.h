#pragma once
// A physical plan as data: what a query does, as operators that take rows from each other. Nothing here depends on C++
// types, so a program can put a plan together, or change one, while it runs. CompiledPlan checks it and makes code.
//
// A plan consists of arrays of nodes, expressions and columns, which refer to each other by position. They may come in
// any order, as long as no node needs its own result. There are three kinds of things because they live differently:
//
//   node        an operator. A HashBuild, an Aggregate or a GroupJoin takes all rows before it passes any on, so it ends
//               a pipeline. All others just work on the row at hand.
//   column      a value that a node adds to the rows, under a name that is its own. It stays available in all later
//               nodes of the pipeline, so nothing ever has to be passed on or dropped: what nobody uses is not computed,
//               not stored and not read.
//   expression  how to compute a value from columns. Equal ones are one, and a pipeline computes each only once.
#include <array>
#include <concepts>
#include <cstdint>
#include <initializer_list>
#include <memory_resource>
#include <span>
#include <variant>
#include <vector>

#include "umb/type.h"

namespace umb::plan {

struct NodeId {
  uint32_t index = UINT32_MAX;
  bool operator==(const NodeId&) const = default;
};
struct ExprId {
  uint32_t index = UINT32_MAX;
  bool operator==(const ExprId&) const = default;
};
struct ColumnId {
  uint32_t index = UINT32_MAX;
  bool operator==(const ColumnId&) const = default;
};
/// A part of one of the lists in the plan.
template <class T>
struct List {
  uint32_t first = 0, count = 0;
};

// ---- Expressions ----------------------------------------------------------------------------------

struct Constant {
  Type type;
  std::array<uint64_t, 2> raw; // the second word is for strings only
  bool operator==(const Constant&) const = default;
};
struct ColumnRef {
  ColumnId column;
  bool operator==(const ColumnRef&) const = default;
};
enum class BinaryOp : uint8_t { Add, Sub, Mul, Less, LessEqual, Equal, NotEqual };
/// Decimals can be added and subtracted if they have the same scale; in a product the scales add up. Comparisons need
/// the same type on both sides. Strings can only be equal to a constant.
struct Binary {
  BinaryOp op;
  ExprId a, b;
  bool operator==(const Binary&) const = default;
};
using Expr = std::variant<Constant, ColumnRef, Binary>;

// ---- Columns --------------------------------------------------------------------------------------

/// Of a Scan: a column of the table.
struct TableColumn {
  uint32_t index;
  bool operator==(const TableColumn&) const = default;
};
/// Of a Project: any value. Of a HashBuild: a value that the entries keep.
struct Computed {
  ExprId value;
  bool operator==(const Computed&) const = default;
};
/// Of a HashProbe or GroupJoin: what the entry that it finds keeps, which is a Computed column of the HashBuild.
struct FromEntry {
  ColumnId kept;
  bool operator==(const FromEntry&) const = default;
};
/// Of an Aggregate: one of its keys.
struct GroupKey {
  uint32_t index;
  bool operator==(const GroupKey&) const = default;
};
enum class Function : uint8_t { CountRows, Sum, Average };
/// Of an Aggregate or GroupJoin. CountRows has no argument; the others take a decimal. An average is a double.
struct Aggregated {
  Function function;
  ExprId argument;
  bool operator==(const Aggregated&) const = default;
};
struct Column {
  NodeId node; // that adds it
  std::variant<TableColumn, Computed, FromEntry, GroupKey, Aggregated> value;
  bool operator==(const Column&) const = default;
};

// ---- Nodes ----------------------------------------------------------------------------------------

/// All rows of a table.
struct Scan {
  uint32_t table; // its number
};
/// Only rows for which all predicates hold.
struct Filter {
  NodeId input;
  List<ExprId> predicates;
};
/// Adds Computed columns. They are made from columns of earlier nodes, not from each other.
struct Project {
  NodeId input;
};
/// Collects the rows in a hash table. No two may have the same key, else running the plan fails.
struct HashBuild {
  NodeId input;
  ExprId key;
};
/// Only rows for which `build`, a HashBuild, has an entry with this key.
struct HashProbe {
  NodeId input, build;
  ExprId key;
};
/// A row for each combination of keys that occurs, in the order of the keys, the first being the most significant.
/// There is an array with a group for every possible combination, so only keys with few values are allowed. Without keys
/// there is always one row; if it stands for no rows, its sums and averages are null.
struct Aggregate {
  NodeId input;
  List<ExprId> keys;
};
/// A join and a GROUP BY the key of the join at once: finds entries like a HashProbe and aggregates into them. Passes
/// on a row for each entry that was found, in no order.
struct GroupJoin {
  NodeId input, build;
  ExprId key;
};
struct SortKey {
  ColumnId column;
  bool descending = false;
};
/// The first `limit` rows in this order. Which of several equal rows come first is not defined.
struct TopK {
  NodeId input;
  List<SortKey> order;
  uint32_t limit;
};
/// The result. Takes the rows of an Aggregate or GroupJoin, with or without a TopK in between.
struct Output {
  NodeId input;
  List<ColumnId> columns;
};
using Node = std::variant<Scan, Filter, Project, HashBuild, HashProbe, Aggregate, GroupJoin, TopK, Output>;

/// Only needed until it is compiled. Everything lies in `memory`, which can be a small buffer on the stack.
struct Plan {
  explicit Plan(std::pmr::memory_resource* memory = std::pmr::get_default_resource());

  NodeId add(const Node& node);
  /// These return the one that is there if it is equal.
  ExprId add(const Expr& expr);
  ColumnId add(const Column& column);
  List<ExprId> list(std::span<const ExprId> items);
  List<ColumnId> list(std::span<const ColumnId> items);
  List<SortKey> list(std::span<const SortKey> items);

  std::pmr::vector<Node> nodes;
  std::pmr::vector<Expr> exprs;
  std::pmr::vector<Column> columns;
  std::pmr::vector<ExprId> exprLists;
  std::pmr::vector<ColumnId> columnLists;
  std::pmr::vector<SortKey> sortKeys;
  NodeId output; // an Output
};

// ---- Writing plans in C++ -------------------------------------------------------------------------

/// A type of constants.
template <class L>
concept Literal = requires { typeOf<L>(); };

/// An expression, for writing others with operators. Whether the types fit is checked with the plan.
class Value {
public:
  Value(Plan* plan, ExprId id) : plan_(plan), id_(id) {}
  ExprId id() const { return id_; }

  friend Value operator+(Value a, Value b) { return a.with(BinaryOp::Add, b); }
  friend Value operator-(Value a, Value b) { return a.with(BinaryOp::Sub, b); }
  friend Value operator*(Value a, Value b) { return a.with(BinaryOp::Mul, b); }
  friend Value operator<(Value a, Value b) { return a.with(BinaryOp::Less, b); }
  friend Value operator<=(Value a, Value b) { return a.with(BinaryOp::LessEqual, b); }
  friend Value operator>(Value a, Value b) { return b < a; }
  friend Value operator>=(Value a, Value b) { return b <= a; }
  friend Value operator==(Value a, Value b) { return a.with(BinaryOp::Equal, b); }
  friend Value operator!=(Value a, Value b) { return a.with(BinaryOp::NotEqual, b); }
  template <Literal L> friend Value operator+(Value a, L b) { return a + a.constant(b); }
  template <Literal L> friend Value operator-(Value a, L b) { return a - a.constant(b); }
  template <Literal L> friend Value operator*(Value a, L b) { return a * a.constant(b); }
  template <Literal L> friend Value operator+(L a, Value b) { return b.constant(a) + b; }
  template <Literal L> friend Value operator-(L a, Value b) { return b.constant(a) - b; }
  template <Literal L> friend Value operator<(Value a, L b) { return a < a.constant(b); }
  template <Literal L> friend Value operator<=(Value a, L b) { return a <= a.constant(b); }
  template <Literal L> friend Value operator>(Value a, L b) { return a > a.constant(b); }
  template <Literal L> friend Value operator>=(Value a, L b) { return a >= a.constant(b); }
  template <Literal L> friend Value operator==(Value a, L b) { return a == a.constant(b); }
  template <Literal L> friend Value operator!=(Value a, L b) { return a != a.constant(b); }

private:
  Value with(BinaryOp op, Value b) const { return {plan_, plan_->add(Expr(Binary{op, id_, b.id_}))}; }
  template <class L>
  Value constant(L v) const {
    Constant c{typeOf<L>(), {}};
    if constexpr (std::same_as<L, ShortString>) c.raw = v.words();
    else c.raw[0] = v.raw;
    return {plan_, plan_->add(Expr(c))};
  }
  Plan* plan_;
  ExprId id_;
};

/// Adds to a plan. Takes lists as spans, so that a program can also make them while it runs.
class Builder {
public:
  explicit Builder(Plan& plan) : plan_(&plan) {}

  template <class Table>
  class ScanOf {
  public:
    ScanOf(Plan* plan, NodeId node) : plan_(plan), node_(node) {}
    operator NodeId() const { return node_; }
    template <class L, class T>
    Value operator[](const umb::Column<Table, L, T>& c) const {
      return {plan_, plan_->add(Expr(ColumnRef{plan_->add(Column{node_, TableColumn{c.index}})}))};
    }

  private:
    Plan* plan_;
    NodeId node_;
  };
  template <class Table>
  ScanOf<Table> scan() { return {plan_, plan_->add(Scan{kTableNumber<Table>})}; }

  NodeId filter(NodeId input, std::span<const Value> predicates) { return plan_->add(Filter{input, list(predicates)}); }
  NodeId filter(NodeId input, std::initializer_list<Value> predicates) { return filter(input, std::span(predicates)); }
  NodeId project(NodeId input) { return plan_->add(Project{input}); }
  NodeId hashBuild(NodeId input, Value key) { return plan_->add(HashBuild{input, key.id()}); }
  NodeId hashProbe(NodeId input, NodeId build, Value key) { return plan_->add(HashProbe{input, build, key.id()}); }
  NodeId aggregate(NodeId input, std::span<const Value> keys) { return plan_->add(Aggregate{input, list(keys)}); }
  NodeId aggregate(NodeId input, std::initializer_list<Value> keys = {}) { return aggregate(input, std::span(keys)); }
  NodeId groupJoin(NodeId input, NodeId build, Value key) { return plan_->add(GroupJoin{input, build, key.id()}); }
  NodeId topK(NodeId input, uint32_t limit, std::span<const SortKey> order) { return plan_->add(TopK{input, plan_->list(order), limit}); }
  NodeId topK(NodeId input, uint32_t limit, std::initializer_list<SortKey> order) { return topK(input, limit, std::span(order)); }
  void output(NodeId input, std::span<const ColumnId> columns) { plan_->output = plan_->add(Output{input, plan_->list(columns)}); }
  void output(NodeId input, std::initializer_list<ColumnId> columns) { output(input, std::span(columns)); }

  /// A column of a Project, or one that the entries of a HashBuild keep.
  ColumnId computed(NodeId node, Value value) { return plan_->add(Column{node, Computed{value.id()}}); }
  /// What the entry found by a HashProbe or GroupJoin keeps.
  ColumnId fromEntry(NodeId node, ColumnId kept) { return plan_->add(Column{node, FromEntry{kept}}); }
  ColumnId groupKey(NodeId node, uint32_t index) { return plan_->add(Column{node, GroupKey{index}}); }
  ColumnId countRows(NodeId node) { return plan_->add(Column{node, Aggregated{Function::CountRows, {}}}); }
  ColumnId sum(NodeId node, Value v) { return plan_->add(Column{node, Aggregated{Function::Sum, v.id()}}); }
  ColumnId average(NodeId node, Value v) { return plan_->add(Column{node, Aggregated{Function::Average, v.id()}}); }
  /// The column in an expression.
  Value value(ColumnId column) { return {plan_, plan_->add(Expr(ColumnRef{column}))}; }

private:
  List<ExprId> list(std::span<const Value> values) {
    const auto first = static_cast<uint32_t>(plan_->exprLists.size());
    for (Value v : values) plan_->exprLists.push_back(v.id());
    return {first, static_cast<uint32_t>(values.size())};
  }
  Plan* plan_;
};

} // namespace umb::plan
