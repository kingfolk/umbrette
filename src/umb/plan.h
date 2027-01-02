#pragma once
// A physical plan as data: what a query does, as operators that take rows from each other. Nothing here depends on C++
// types, so a program can put a plan together, or change one, while it runs. CompiledPlan checks it and makes code.
//
// A plan consists of arrays of nodes, expressions and columns, which refer to each other by position. They may come in
// any order, as long as no node needs its own result. There are three kinds of things because they live differently:
//
//   node        an operator. A HashBuild, an Aggregate, a GroupJoin or a Collect takes all rows before it passes any on, so
//               it ends a pipeline. All others just work on the row at hand, except that a TopK puts the rows of one of
//               these in order.
//   column      a value that a node adds to the rows, under a name that is its own. It stays available in all later
//               nodes of the pipeline, so nothing ever has to be passed on or dropped: what nobody uses is not computed,
//               not stored and not read.
//   expression  how to compute a value from columns. Equal ones are one, and a pipeline computes each only once.
#include <array>
#include <concepts>
#include <cstdint>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "umb/type.h"
#include "umb/vector_filter.h"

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
  std::array<uint64_t, 2> raw; // the second word is for strings only. Numbers have a sign
  bool null = false;
  bool operator==(const Constant&) const = default;
};
struct ColumnRef {
  ColumnId column;
  bool operator==(const ColumnRef&) const = default;
};
enum class BinaryOp : uint8_t { Add, Sub, Mul, Div, Less, LessEqual, Equal, NotEqual, And, Or };
/// Decimals can be added and subtracted if they have the same scale; in a product the scales add up. There are also
/// doubles, and only those can be divided. Comparisons need the same type on both sides. Strings can only be equal to a
/// constant. Null and three truth values work as in SQL; dividing by zero gives null.
struct Binary {
  BinaryOp op;
  ExprId a, b;
  bool operator==(const Binary&) const = default;
};
enum class UnaryOp : uint8_t {
  Not,
  IsNull,
  ToDouble, // of a decimal or a count
  Rescale,  // a decimal with `amount` more digits behind the point, or a count as a decimal
  Year,     // of a date, as a decimal
  Days,     // of a date, as a decimal: how many there are from 1992-01-01 to it
  Floor,    // of a double: the largest whole number that is not above it, as a decimal
  Ceiling,  // the smallest one that is not below it
  Round,    // of a double: the nearest decimal with `amount` digits behind the point, away from zero if there are two
};
/// Between which all values of a double lie for sure. They are slightly further apart than computing with doubles says.
struct Reals {
  double lo = -std::numeric_limits<double>::infinity(), hi = std::numeric_limits<double>::infinity();
  bool isKnown() const { return std::isfinite(lo) && std::isfinite(hi); }
  bool canBeZero() const { return lo <= 0 && hi >= 0; }
};
/// Of decimals with these extremes as they are kept.
Reals realsOf(double lo, double hi, uint32_t scale);
/// Of what Add, Sub, Mul or Div makes of two doubles.
Reals realsOf(BinaryOp op, const Reals& a, const Reals& b);
Reals bothOf(const Reals& a, const Reals& b);
/// The extremes of Floor, Ceiling or Round, and zero in between. Nothing if they are not known.
std::optional<std::pair<int64_t, int64_t>> wholesOf(UnaryOp op, const Reals& a, uint32_t amount);

struct Unary {
  UnaryOp op;
  ExprId a;
  uint32_t amount = 0;
  bool operator==(const Unary&) const = default;
};
/// `then` if the condition holds, and `otherwise` if not or if it is null. Both have the same type.
struct Case {
  ExprId condition, then, otherwise;
  bool operator==(const Case&) const = default;
};
/// bytes[value - first] in the plan, as a value of this type. Null if the value lies outside.
struct Mapped {
  ExprId value;
  int64_t first;
  List<uint8_t> bytes;
  Type type;
  bool operator==(const Mapped& o) const {
    return value == o.value && first == o.first && bytes.first == o.bytes.first && bytes.count == o.bytes.count && type == o.type;
  }
};
/// Other values for those from `first` on, in a table that has to exist as long as the code: numbers[value - first + 1] + base.
struct Translation {
  int64_t first;
  std::span<const uint32_t> numbers; // numbers[0] is for null, where any number will do
  uint32_t largest;                  // that there can be
  int64_t base = 0;
};
/// What a value becomes, as one of this type. There has to be a number for every value that is possible.
struct Translated {
  ExprId value;
  const Translation* by; // which is only needed until the plan is compiled
  Type type;
  bool operator==(const Translated&) const = default;
};
/// Whether the string matches. Only for a text column of the table that the pipeline scans.
struct TextTest {
  ColumnId column;
  uint32_t pattern; // in the plan
  bool operator==(const TextTest&) const = default;
};
/// The value of a column in the only row of an Aggregate without keys or of a Collect, or null if that has no row. If
/// there are several rows, running the plan fails.
struct Scalar {
  ColumnId column;
  bool operator==(const Scalar&) const = default;
};
/// A value that is known only when the plan runs, and then the same in all rows. The code knows its type and its range, and
/// running the plan checks these. So a plan can run several times at once with different ones. There are none for strings and texts.
struct Parameter {
  uint32_t index; // of the values that run() gets
  Type type;
  int64_t lo = INT64_MIN, hi = INT64_MAX; // not for doubles
  bool nullable = false;
  bool operator==(const Parameter&) const = default;
};
using Expr = std::variant<Constant, ColumnRef, Binary, Unary, Case, Mapped, TextTest, Scalar, Parameter, Translated>;
/// What a Parameter stands for in one execution.
struct ParameterValue {
  int64_t value = 0; // of a double its bits
  bool null = false;
};

// ---- Columns --------------------------------------------------------------------------------------

/// Of a Scan: a column of the table.
struct TableColumn {
  uint32_t index;
  bool operator==(const TableColumn&) const = default;
};
/// Of a Project: any value. Of a HashBuild or Collect: a value that the entries or rows keep.
struct Computed {
  ExprId value;
  bool operator==(const Computed&) const = default;
};
/// Of a HashProbe or GroupJoin: what the entry that it finds keeps, which is a Computed column of the HashBuild, or any
/// column of the Aggregate or GroupJoin. Null if there is no entry.
struct FromEntry {
  ColumnId kept;
  bool operator==(const FromEntry&) const = default;
};
/// Of an Aggregate: one of its keys.
struct GroupKey {
  uint32_t index;
  bool operator==(const GroupKey&) const = default;
};
/// Of a HashProbe of the kind Mark: whether there is an entry.
struct Found {
  bool operator==(const Found&) const = default;
};
enum class Function : uint8_t { CountRows, Count, Sum, Average, Min, Max, Any };
/// Of an Aggregate or GroupJoin. CountRows has no argument; Sum and Average take a decimal or a double. An average is a
/// double. Nulls do not count, and without other values all but the counts are null. Any is for an argument that is the
/// same in all rows of the group.
struct Aggregated {
  Function function;
  ExprId argument;
  bool operator==(const Aggregated&) const = default;
};
struct Column {
  NodeId node; // that adds it
  std::variant<TableColumn, Computed, FromEntry, GroupKey, Aggregated, Found> value;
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
enum class Duplicates : uint8_t {
  Refuse, // running the plan fails
  Keep,   // a probe finds all of them
  Drop,   // only one of them stays
};
enum class Placement : uint8_t {
  Hashed,
  Direct, // an entry for every possible combination of keys, where the keys say. Not if there can be several for a key
};
/// Collects the rows in a table, except those where a key is null.
struct HashBuild {
  NodeId input;
  List<ExprId> keys;
  Duplicates duplicates = Duplicates::Refuse;
  Placement placement = Placement::Hashed;
  bool readFirst = false; // for Duplicates::Drop in a Direct table, see GroupJoin
};
enum class Join : uint8_t {
  Inner, // a row for each entry with these keys
  Semi,  // only rows for which there is an entry
  Anti,  // only rows for which there is none
  Outer, // like Inner, but rows without an entry stay as well
  Mark,  // all rows; the column Found tells whether there is an entry
};
/// Looks into `build`, a HashBuild, an Aggregate that is Shared or Local, or a GroupJoin, of which only entries with a row
/// count. No entry has the keys of a row if one of them is null.
struct HashProbe {
  NodeId input, build;
  List<ExprId> keys;
  Join join = Join::Inner;
};
enum class Grouping : uint8_t {
  Array, // with a group for every possible combination, so only keys with few values are allowed. Groups have the order of their keys
  Hash,
  Partitioned, // like Hash, but workers do not look for the group of a row before all rows are there. Better if most groups
               // have only a few rows, and otherwise only slower
  Shared, // like Array, but there is only one, in which all workers change the groups by atomic instructions. So there can
          // be many groups, but no sums of doubles
  Local,  // like Shared, but each worker adds up in arrays of its own, which are added to the groups at the end. Only for
          // counts and for sums of numbers that are never negative
};
constexpr bool isDirect(Grouping g) { return g == Grouping::Shared || g == Grouping::Local; }
/// A row for each combination of keys that occurs. Without keys there is always one row; if it stands for no rows, its
/// sums and averages are null.
struct Aggregate {
  NodeId input;
  List<ExprId> keys;
  Grouping grouping = Grouping::Array;
  bool readFirst = false; // for Grouping::Shared, see GroupJoin
};
/// Keeps its Computed columns of all rows.
struct Collect {
  NodeId input;
};
/// A join and a GROUP BY the key of the join at once: finds entries like a HashProbe and aggregates into them. Passes
/// on a row for each entry that was found, in no order.
struct GroupJoin {
  NodeId input, build;
  List<ExprId> keys;
  /// Each worker adds up in arrays of its own, which are added to the entries at the end, like with Grouping::Local. Only
  /// for entries in a Direct table, and only the first counts and sums of numbers that are never negative; all others go to
  /// the entry at once. Better if there are many rows for an entry, or for some of them.
  bool own = false;
  /// Rows look at a minimum or a maximum before they change it, and most find that they need not. Better if many rows have the
  /// same key, as workers can read a field at the same time but have to wait for each other to write it. Else the branch costs more.
  bool readFirst = false;
};
struct SortKey {
  ColumnId column;
  bool descending = false;
  bool nullsFirst = false;
};
/// The first `limit` rows in this order after the first `skip`. Takes the rows of a node that ends a pipeline. Which of
/// several equal rows come first is not defined.
struct TopK {
  static constexpr uint64_t kAll = UINT64_MAX;
  NodeId input;
  List<SortKey> order;
  uint64_t limit;
  uint64_t skip = 0;
};
/// The result. Takes the rows of a node that ends a pipeline, with or without a TopK in between.
struct Output {
  NodeId input;
  List<ColumnId> columns;
};
using Node = std::variant<Scan, Filter, Project, HashBuild, HashProbe, Aggregate, GroupJoin, Collect, TopK, Output>;

/// What a TextTest wants: LIKE a pattern, or less than a text, or at most that.
struct TextPattern {
  TextFilter::Test test;
  LikePattern pattern;
};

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
  List<uint8_t> list(std::span<const uint8_t> items);
  uint32_t add(const TextPattern& pattern);

  std::pmr::vector<Node> nodes;
  std::pmr::vector<Expr> exprs;
  std::pmr::vector<Column> columns;
  std::pmr::vector<ExprId> exprLists;
  std::pmr::vector<ColumnId> columnLists;
  std::pmr::vector<SortKey> sortKeys;
  std::pmr::vector<uint8_t> bytes;
  std::pmr::vector<TextPattern> patterns;
  NodeId output; // an Output

  /// What has been added, to find it again.
  struct Known {
    explicit Known(std::pmr::memory_resource* memory) : hashes(memory), slots(memory) {}
    std::pmr::vector<uint32_t> hashes;
    std::pmr::vector<uint32_t> slots; // a hash table with positions counted from 1, or empty if there are only few
  };

private:
  Known knownExprs_, knownColumns_;
};
/// For people to read. A column is a number after #, and each node names those that it adds.
std::string toString(const Plan& plan);

// ---- Writing plans in C++ -------------------------------------------------------------------------

/// A type of constants.
template <class L>
concept Literal = requires { typeOf<L>(); };
template <Literal L>
Constant constantOf(L v) {
  Constant c{typeOf<L>(), {}};
  if constexpr (std::same_as<L, ShortString>) c.raw = v.words();
  else c.raw[0] = v.raw;
  return c;
}

/// An expression, for writing others with operators. Whether the types fit is checked with the plan.
class Value {
public:
  Value(Plan* plan, ExprId id) : plan_(plan), id_(id) {}
  ExprId id() const { return id_; }

  friend Value operator+(Value a, Value b) { return a.with(BinaryOp::Add, b); }
  friend Value operator-(Value a, Value b) { return a.with(BinaryOp::Sub, b); }
  friend Value operator*(Value a, Value b) { return a.with(BinaryOp::Mul, b); }
  friend Value operator/(Value a, Value b) { return a.with(BinaryOp::Div, b); }
  friend Value operator&&(Value a, Value b) { return a.with(BinaryOp::And, b); }
  friend Value operator||(Value a, Value b) { return a.with(BinaryOp::Or, b); }
  friend Value operator!(Value a) { return a.with(UnaryOp::Not); }
  Value with(BinaryOp op, Value b) const { return {plan_, plan_->add(Expr(Binary{op, id_, b.id_}))}; }
  Value isNull() const { return with(UnaryOp::IsNull); }
  Value toDouble() const { return with(UnaryOp::ToDouble); }
  Value rescale(uint32_t digits) const { return with(UnaryOp::Rescale, digits); }
  Value year() const { return with(UnaryOp::Year); }
  Value days() const { return with(UnaryOp::Days); }
  Value floor() const { return with(UnaryOp::Floor); }
  Value ceiling() const { return with(UnaryOp::Ceiling); }
  Value round(uint32_t digits) const { return with(UnaryOp::Round, digits); }
  Value choose(Value then, Value otherwise) const { return {plan_, plan_->add(Expr(Case{id_, then.id_, otherwise.id_}))}; }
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
  Value with(UnaryOp op, uint32_t amount = 0) const { return {plan_, plan_->add(Expr(Unary{op, id_, amount}))}; }
  template <class L>
  Value constant(L v) const {
    return {plan_, plan_->add(Expr(constantOf(v)))};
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

  /// Whether a text column of the table that the pipeline scans matches the pattern.
  Value like(Value text, std::string_view pattern) {
    const uint32_t index = plan_->add(TextPattern{TextFilter::Test::Like, LikePattern(pattern)});
    return {plan_, plan_->add(Expr(TextTest{std::get<ColumnRef>(plan_->exprs[text.id().index]).column, index}))};
  }
  /// bytes[v - first] as a value of the type, or null for other values.
  Value mapped(Value v, int64_t first, std::span<const uint8_t> bytes, Type type) {
    return {plan_, plan_->add(Expr(Mapped{v.id(), first, plan_->list(bytes), type}))};
  }
  /// test(x) for a value from `first` to `last`, asked for all of them now.
  template <class F>
  Value where(Value v, uint8_t first, uint8_t last, F&& test) {
    std::array<uint8_t, 256> results;
    for (unsigned x = first; x <= last; ++x) results[x - first] = test(x);
    return mapped(v, first, std::span(results).first(last - first + 1u), typeOf<bool>());
  }

  NodeId filter(NodeId input, std::span<const Value> predicates) { return plan_->add(Filter{input, list(predicates)}); }
  NodeId filter(NodeId input, std::initializer_list<Value> predicates) { return filter(input, std::span(predicates)); }
  NodeId project(NodeId input) { return plan_->add(Project{input}); }
  NodeId hashBuild(NodeId input, std::span<const Value> keys, Duplicates duplicates = Duplicates::Refuse, Placement placement = Placement::Hashed) {
    return plan_->add(HashBuild{input, list(keys), duplicates, placement});
  }
  NodeId hashBuild(NodeId input, Value key, Duplicates duplicates = Duplicates::Refuse, Placement placement = Placement::Hashed) {
    return hashBuild(input, std::span(&key, 1), duplicates, placement);
  }
  NodeId directBuild(NodeId input, Value key) { return hashBuild(input, key, Duplicates::Refuse, Placement::Direct); }
  NodeId hashProbe(NodeId input, NodeId build, std::span<const Value> keys, Join join = Join::Inner) {
    return plan_->add(HashProbe{input, build, list(keys), join});
  }
  NodeId hashProbe(NodeId input, NodeId build, Value key, Join join = Join::Inner) { return hashProbe(input, build, std::span(&key, 1), join); }
  NodeId aggregate(NodeId input, std::span<const Value> keys, Grouping grouping = Grouping::Array) { return plan_->add(Aggregate{input, list(keys), grouping}); }
  NodeId aggregate(NodeId input, std::initializer_list<Value> keys = {}, Grouping grouping = Grouping::Array) { return aggregate(input, std::span(keys), grouping); }
  NodeId groupJoin(NodeId input, NodeId build, Value key) { return plan_->add(GroupJoin{input, build, list(std::span(&key, 1))}); }
  NodeId collect(NodeId input) { return plan_->add(Collect{input}); }
  NodeId topK(NodeId input, uint32_t limit, std::span<const SortKey> order) { return plan_->add(TopK{input, plan_->list(order), limit}); }
  NodeId topK(NodeId input, uint32_t limit, std::initializer_list<SortKey> order) { return topK(input, limit, std::span(order)); }
  void output(NodeId input, std::span<const ColumnId> columns) { plan_->output = plan_->add(Output{input, plan_->list(columns)}); }
  void output(NodeId input, std::initializer_list<ColumnId> columns) { output(input, std::span(columns)); }

  /// A column of a Project, or one that a HashBuild or Collect keeps.
  ColumnId computed(NodeId node, Value value) { return plan_->add(Column{node, Computed{value.id()}}); }
  /// What the entry found by a HashProbe or GroupJoin keeps.
  ColumnId fromEntry(NodeId node, ColumnId kept) { return plan_->add(Column{node, FromEntry{kept}}); }
  ColumnId groupKey(NodeId node, uint32_t index) { return plan_->add(Column{node, GroupKey{index}}); }
  ColumnId countRows(NodeId node) { return plan_->add(Column{node, Aggregated{Function::CountRows, {}}}); }
  ColumnId sum(NodeId node, Value v) { return plan_->add(Column{node, Aggregated{Function::Sum, v.id()}}); }
  ColumnId average(NodeId node, Value v) { return aggregated(node, Function::Average, v); }
  ColumnId aggregated(NodeId node, Function function, Value v) { return plan_->add(Column{node, Aggregated{function, v.id()}}); }
  ColumnId found(NodeId node) { return plan_->add(Column{node, Found{}}); }
  template <Literal L>
  Value constant(L v) { return {plan_, plan_->add(Expr(constantOf(v)))}; }
  Value parameter(const Parameter& p) { return {plan_, plan_->add(Expr(p))}; }
  Value null(Type type) { return {plan_, plan_->add(Expr(Constant{.type = type, .raw = {}, .null = true}))}; }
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
