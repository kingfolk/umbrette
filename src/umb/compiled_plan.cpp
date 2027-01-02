#include "umb/compiled_plan.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <utility>

#include "umb/memory.h"

namespace umb::plan {

using ir::CompileError;

namespace {

template <class... F>
struct Overloaded : F... {
  using F::operator()...;
};

/// For the cases of a `match`. Otherwise each call would put references to everything that they use on the stack.
#define UMB_INLINE __attribute__((always_inline))

/// f of what the variant holds. std::visit does the same with a call that cannot be inlined.
template <size_t I = 0, class... T, class F>
UMB_INLINE inline decltype(auto) match(const std::variant<T...>& v, F&& f) {
  if constexpr (I + 1 == sizeof...(T)) return f(*std::get_if<I>(&v));
  else if (v.index() == I) return f(*std::get_if<I>(&v));
  else return match<I + 1>(v, std::forward<F>(f));
}

const char* nameOf(const Node& node) {
  constexpr const char* kNames[]{"scan", "filter", "project", "hash build", "hash probe", "aggregate", "group join", "collect", "top k", "output"};
  static_assert(std::size(kNames) == std::variant_size_v<Node>);
  return kNames[node.index()];
}
const char* nameOf(BinaryOp op) {
  switch (op) {
  case BinaryOp::Add: return "+";
  case BinaryOp::Sub: return "-";
  case BinaryOp::Mul: return "*";
  case BinaryOp::Div: return "/";
  case BinaryOp::Less: return "<";
  case BinaryOp::LessEqual: return "<=";
  case BinaryOp::Equal: return "=";
  case BinaryOp::NotEqual: return "<>";
  case BinaryOp::And: return "and";
  case BinaryOp::Or: return "or";
  }
  return "?";
}

/// Fields are as narrow as their values allow.
uint8_t bytesFor(uint64_t largest) { return largest <= UINT8_MAX ? 1 : largest <= UINT16_MAX ? 2 : largest <= UINT32_MAX ? 4 : 8; }

/// Wide enough for whatever can happen to two numbers of 64 bits.
using Int = __int128;
constexpr Int kLargest = INT64_MAX, kSmallest = -kLargest; // one less would leave no room for a null
constexpr Int kPowers = Int{1} << 64;

Int multiply(Int a, Int b) {
  if (a == static_cast<int64_t>(a) && b == static_cast<int64_t>(b)) return Int{static_cast<int64_t>(a)} * static_cast<int64_t>(b); // one instruction instead of a call
  Int r;
  if (!__builtin_mul_overflow(a, b, &r)) return r;
  return (a < 0) == (b < 0) ? kPowers << 62 : -(kPowers << 62);
}
/// The same if it is enough to know that the result is large.
uint64_t multiplySaturating(uint64_t a, uint64_t b) {
  uint64_t r;
  return __builtin_mul_overflow(a, b, &r) ? UINT64_MAX : r;
}

/// How a value lies in memory: as its distance from `base`. If it can be null, 0 stands for that.
struct Encoding {
  Int base = 0;
  uint8_t bytes = 8;
  bool nullable = false;
};

} // namespace

void checkSchedule(std::span<const Stage> stages) {
  const auto fail = [](const char* what) { throw std::logic_error(std::string("schedule: ") + what); };
  uint64_t released = 0;
  for (size_t i = 0; i < stages.size(); ++i) {
    if (i >= 64 || stages[i].after >> i) fail("a pipeline waits for itself or a later one");
    const auto isDone = [&](size_t earlier) { return stages[i].after >> earlier & 1; };
    for (const TableUse& use : stages[i].uses) {
      if (released >> use.table & 1) fail("a table is used after it was given back");
      bool filled = false;
      for (size_t earlier = 0; earlier < i; ++earlier)
        for (const TableUse& other : stages[earlier].uses) {
          if (other.table != use.table) continue;
          if (use.access == Access::Write) fail("a table is used before it is filled, or filled twice");
          if (!isDone(earlier) && (use.access != Access::Read || other.access != Access::Read)) fail("a table can change while it is used");
          filled |= other.access == Access::Write;
        }
      if (use.access != Access::Write && !filled) fail("nobody fills a table that is used");
    }
    released |= stages[i].releases;
  }
}

/// Works out what the plan says, and then translates it, one pipeline after the other.
///
/// The IR has no negative numbers, and no nulls. So a value is a Number: an IR value, the distance from it to the value
/// that it stands for, which is known while compiling, and perhaps an IR value that tells whether there is one at all.
/// Where values lie in memory, the distance depends only on what is known about their range, so whoever reads them
/// knows it. Conditions are two IR values, for "true" and for "false", of which mostly only one is ever asked for.
class CompiledPlan::Planner {
public:
  Planner(CompiledPlan& result, const Plan& plan, std::span<const TableData> tables, std::pmr::memory_resource* scratch)
      : result_(result), plan_(plan), tables_(tables), nodes_(plan.nodes.size(), scratch), exprs_(plan.exprs.size(), scratch),
        columns_(plan.columns.size(), scratch), pipes_(scratch), chain_(scratch), states_(scratch), keys_(scratch), predicates_(scratch), values_(scratch), bytes_(scratch) {
    if (std::max({nodes_.size(), exprs_.size(), columns_.size()}) > kMaxItems) throw CompileError("the plan is too large");
    nodeCount_ = static_cast<uint32_t>(nodes_.size()), exprCount_ = static_cast<uint32_t>(exprs_.size()), columnCount_ = static_cast<uint32_t>(columns_.size());
    pipes_.reserve(8);
    chain_.reserve(plan.nodes.size());
    states_.reserve(16);
    keys_.reserve(8);
    predicates_.reserve(8);
  }

  void compile(Compiler& compiler, Strategy strategy) {
    findPipelines();
    resolveAll();
    for (uint32_t i = 0; i < pipes_.size(); ++i) check(i);
    layOut();
    planOutput();
    result_.pipelines_.reserve(pipes_.size());
    for (Pipe& p : pipes_) result_.pipelines_.push_back({{}, p.table, p.source == kNone ? kNone : planSource(p), p.after, p.firstUse, p.useCount});
    checkSchedule(result_.stages());

    ir::SumBounds bounds;
    std::optional<Compiler::Batch> batch;
    if (pipes_.size() > 1) batch.emplace(compiler);
    for (uint32_t i = 0; i < pipes_.size(); ++i) {
      const char* name = pipes_[i].table == kNone ? "rows" : tables_[pipes_[i].table].schema->name;
      result_.pipelines_[i].code.emplace(compiler.build(name, pipes_[i].rows, strategy, &bounds, [&](ir::Function& fn) { translate(i, fn); }, headBytes(i)));
    }
    if (!batch) return;
    result_.code_ = batch->publish();
    for (Pipeline& p : result_.pipelines_) p.code->place(result_.code_);
  }

private:
  static constexpr size_t kMaxItems = 4096;
  static constexpr uint32_t kMaxDepth = 256; // of expressions in each other, so that recursion ends in time
  static constexpr uint64_t kMaxGroups = 1 << 16;
  static constexpr uint64_t kMaxMap = 1 << 16;
  static constexpr size_t kMaxInits = 4, kMaxLocal = 4;
  static constexpr uint64_t kMaxEntries = uint64_t{1} << 32;
  static constexpr uint32_t kNone = UINT32_MAX;
  static constexpr uint32_t kRows = kNone - 1; // for ColumnInfo::count: that of all rows of the group
  static constexpr ir::ValueId kNever{UINT32_MAX}; // for Number::valid of a value that is never null

  enum class State : uint8_t { New, Open, Done };
  struct NodeInfo {
    State state = State::New;
    uint32_t pipe = kNone;    // the one that it ends
    uint32_t reachedIn = 0;   // the last pass that came by, see pass_
    uint32_t firstColumn = kNone, lastColumn = kNone; // those that somebody needs
    ir::ValueId entry{kNone}; // address of what a probe has found, or of a row
    ir::ValueId found{kNone}; // whether there is one, if that is not sure
    ir::ValueId present{kNone}; // the field of the entry that is zero if there is no row, if it has been read
    Handle presentField;        // which one that is
  };
  struct Number {
    ir::ValueId ir{kNone};
    ir::ValueId valid = kNever; // a predicate or a bit
    Int base = 0;               // the value is ir + base
    bool zeroIfNull = false;    // `ir` is zero then, else anything in its range
  };
  /// What is known about the value of an expression or a column.
  struct Info {
    State state = State::New; // Done if somebody needs it
    bool nullable = false;
    bool split = false;       // a condition of which both sides are needed, or a value with a null that a map adds
    bool overflows = false;   // the exact result may take more than 64 bits
    uint32_t depth = 0;
    Type type;
    Int lo = 0, hi = 0;
    Reals reals;              // of a double
    uint32_t seenIn = 0, madeIn = 0; // passes that have checked it and that have made `number`
    uint32_t heldIn[2] = {0, 0};     // and `holds`,
    uint32_t testedIn = 0;           // and `test`
    uint32_t lastState = kNone;      // in states_, with this argument
    ir::ValueId test{kNone};         // TextTest: the outcome as the runtime writes it down
    ir::ValueId holds[2] = {{kNone}, {kNone}}; // conditions: whether it is false, and whether it is true
    Number number;
  };
  struct ColumnInfo : Info {
    uint32_t next = kNone; // of the same node
    Encoding encoding;     // in an entry, a row or a group
    Handle field;
    uint32_t aggregate = kNone, count = kNone; // positions in states_: what it reads and how many values that stands for
    uint32_t key = kNone; // of a direct table: the key that has the same value
  };
  /// A key of a hash table, for all pipelines that use it, or of a group.
  struct KeyPart {
    Int lo, hi;
    Type type;
    uint64_t width = 1; // how many values there can be; 0 if the key has a word for itself
    uint32_t word = 0;  // of a group in a row store, where it lies
    bool nulls = false; // `lo` stands for null
  };
  struct Pipe {
    NodeId sink;
    uint32_t table = kNone;                 // that it scans, or
    uint32_t source = kNone;                // the pipeline whose rows it takes, perhaps
    NodeId sorted{kNone};                   // in the order of this TopK
    uint32_t firstNode = 0, nodeCount = 0;  // in chain_, from the scan to the last one before the sink
    uint64_t after = 0;
    uint32_t firstUse = 0, useCount = 0;    // in uses_ of the result
    uint32_t firstState = 0, stateCount = 0; // in states_
    uint32_t firstKey = 0, keyCount = 0;    // in keys_
    uint64_t rows = 0;                      // at most so many go in,
    uint64_t rowBound = 0;                  // reach the end
    uint64_t rowsOut = 0;                   // and come out for whoever reads them
    uint32_t count = kNone;                 // in states_: how many rows each group stands for
    uint32_t presence = kNone;              // and what tells in a direct table whether there is a group
    uint64_t groups = 1;
    bool wide = false;                      // HashBuild: the keys need 64 bits
    bool noKey = false;                     // HashBuild: some probe needs a key that no entry has
    bool scalar = false;                    // somebody needs the values of its only row
    bool isRead = false;                    // another pipeline takes its rows
    HashTableSlot<void> hashed;             // HashBuild
    Handle key;                             // of its entries
    GroupsSlot array;                       // Aggregate with an array of groups
    RowsSlot store;                         // Aggregate with a hash table, Collect
    DenseSlot direct;                       // direct HashBuild or Aggregate:
    uint64_t entries = 0;                   // so many at most,
    ColumnId measured{kNone};               // or as many as the largest of these counts says,
    uint32_t ofTable = kNone, ofColumn = 0; // or the largest value of this column in the whole table,
    uint64_t atLeast = 0;                   // but enough for this one
    bool isMeasured() const { return measured.index != kNone || ofTable != kNone; }
    Handle present;                         // a field that is zero where there is no row
    uint8_t presentBytes = 8;
    uint64_t presentLargest = 1;            // and what it can be at most
    Handle single;                          // the only row in the state
    const Layout* fields = nullptr;         // of an entry, a group or a row; none if they are in the state
    uint32_t words = 0;                     // keys of a group in `store`, 64 bits each
    uint32_t rowBytes = 0;                  // in `store`
  };
  enum class Kind : uint8_t { Rows, Values, Sum, Min, Max, Any };
  enum class Form : uint8_t { Plain, Wrapping, Wide, Real }; // of a Sum: not negative; has a sign; 128 bits; doubles
  struct State_ { // what a group keeps
    Kind kind;
    ExprId argument;
    Form form = Form::Plain;
    Handle field;
    uint8_t bytes = sizeof(uint64_t);
    uint32_t next = kNone; // with the same argument
    bool own = false;      // of a GroupJoin: each worker has an array for it
  };

  // ---- Errors and access by position --------------------------------------------------------------

  /// `at_` is the node that is being looked at.
  [[noreturn]] void fail(const std::string& what) const {
    throw CompileError(at_.index < plan_.nodes.size() ? std::format("node {} ({}): {}", at_.index, nameOf(plan_.nodes[at_.index]), what) : what);
  }
  [[noreturn]] void missing(uint32_t index) const { fail(std::format("there is no number {} in the plan", index)); }
  const Node& node(NodeId id) const {
    if (id.index >= nodeCount_) [[unlikely]] missing(id.index);
    return plan_.nodes[id.index];
  }
  const Expr& expression(ExprId id) const {
    if (id.index >= exprCount_) [[unlikely]] missing(id.index);
    return plan_.exprs[id.index];
  }
  const Column& column(ColumnId id) const {
    if (id.index >= columnCount_) [[unlikely]] missing(id.index);
    return plan_.columns[id.index];
  }
  template <class T>
  std::span<const T> items(const std::pmr::vector<T>& all, List<T> list) const {
    if (list.first > all.size() || list.count > all.size() - list.first) fail("a list ends behind the plan");
    return std::span(all).subspan(list.first, list.count);
  }
  std::span<const NodeId> chain(const Pipe& p) const { return std::span(chain_).subspan(p.firstNode, p.nodeCount); }
  std::span<State_> states(const Pipe& p) { return std::span(states_).subspan(p.firstState, p.stateCount); }
  std::span<KeyPart> keys(const Pipe& p) { return std::span(keys_).subspan(p.firstKey, p.keyCount); }
  std::span<const KeyPart> keys(const Pipe& p) const { return std::span(keys_).subspan(p.firstKey, p.keyCount); }
  template <class F>
  void forEachColumn(NodeId id, F&& f) {
    for (uint32_t c = nodes_[id.index].firstColumn; c != kNone; c = columns_[c].next) f(plan_.columns[c], columns_[c]);
  }
  static bool endsPipeline(const Node& n) {
    return std::holds_alternative<HashBuild>(n) || std::holds_alternative<Aggregate>(n) || std::holds_alternative<GroupJoin>(n) || std::holds_alternative<Collect>(n);
  }
  Pipe& pipeOf(NodeId sink) { return pipes_[nodes_[sink.index].pipe]; }
  const Pipe& pipeOf(NodeId sink) const { return pipes_[nodes_[sink.index].pipe]; }
  /// The node that has made the entries in which a probe looks.
  NodeId tableOf(NodeId build) const {
    const auto* join = std::get_if<GroupJoin>(&node(build));
    return join ? join->build : build;
  }
  static bool isDirect(const Node& n) {
    if (const auto* build = std::get_if<HashBuild>(&n)) return build->placement == Placement::Direct;
    const auto* a = std::get_if<Aggregate>(&n);
    return a && a->keys.count && plan::isDirect(a->grouping);
  }
  const Aggregate* asArray(const Node& n) const {
    const auto* a = std::get_if<Aggregate>(&n);
    return a && a->keys.count && a->grouping == Grouping::Array ? a : nullptr;
  }
  const Aggregate* asSingle(const Node& n) const {
    const auto* a = std::get_if<Aggregate>(&n);
    return a && !a->keys.count ? a : nullptr;
  }

  // ---- Pipelines ----------------------------------------------------------------------------------

  void findPipelines() {
    for (const Expr& e : plan_.exprs) // in the order in which they were added, so one in another comes first
      if (const auto* s = std::get_if<Scalar>(&e)) {
        const NodeId from = column(s->column).node;
        const Node& n = node(from);
        at_ = from;
        if (!asSingle(n) && !std::holds_alternative<Collect>(n)) fail("does not have a single row");
        visit(from);
        pipeOf(from).scalar = true;
      }
    const auto* output = plan_.output.index < plan_.nodes.size() ? std::get_if<Output>(&node(plan_.output)) : nullptr;
    at_ = {};
    if (!output) fail("the plan has to end with an output");
    at_ = plan_.output;
    source_ = output->input;
    if (const auto* top = std::get_if<TopK>(&node(source_))) at_ = source_, source_ = top->input;
    const Node& from = node(source_);
    at_ = source_;
    if (!endsPipeline(from) || std::holds_alternative<HashBuild>(from)) fail("only the rows of an aggregate, a group join or a collect can be the result");
    visit(source_);
  }

  /// Comes back after everything that the node needs, so pipelines are found in an order in which they can run.
  void visit(NodeId id) {
    const Node& n = node(id);
    NodeInfo& info = nodes_[id.index];
    if (info.state == State::Done) return;
    at_ = id;
    if (info.state == State::Open) fail("needs its own result");
    if (++depth_ > 4 * kMaxDepth) fail("the plan is nested too deeply");
    info.state = State::Open;
    const NodeId* input = nullptr;
    const NodeId* build = nullptr;
    match(n, Overloaded{[](const Scan&) UMB_INLINE {},
                          [&](const auto& x) UMB_INLINE {
                            input = &x.input;
                            if constexpr (requires { x.build; }) build = &x.build;
                          }});
    if (input) visit(*input);
    if (build) visit(*build);
    --depth_;
    info.state = State::Done;
    at_ = id;
    if (endsPipeline(n)) endPipeline(id, *input, build);
  }

  void endPipeline(NodeId sink, NodeId input, const NodeId* build) {
    const auto number = static_cast<uint32_t>(pipes_.size());
    if (number == 64) fail("the plan has too many pipelines");
    Pipe p{.sink = sink, .firstNode = static_cast<uint32_t>(chain_.size())};
    std::pmr::vector<TableUse>& uses = result_.uses_;
    const auto firstUse = static_cast<uint32_t>(uses.size());
    uint64_t matches = 1;
    const auto use = [&](NodeId table, Access access, uint32_t keyCount) -> Duplicates {
      const auto* filling = std::get_if<HashBuild>(&node(table));
      const auto* groups = std::get_if<Aggregate>(&node(table));
      const auto* join = std::get_if<GroupJoin>(&node(table));
      if (!filling && (access == Access::Update || (!join && !isDirect(node(table))))) fail(std::format("needs a hash build to look into, not a {}", nameOf(node(table))));
      const uint32_t keys = filling ? filling->keys.count : join ? join->keys.count : groups->keys.count;
      if (keys != keyCount) fail(std::format("looks for {} keys in a table with {}", keyCount, keys));
      const uint32_t filledBy = nodes_[table.index].pipe;
      uses.push_back({filledBy, access});
      p.after |= uint64_t{1} << filledBy | pipes_[filledBy].after;
      return filling ? filling->duplicates : Duplicates::Refuse;
    };
    for (NodeId id = input;; ) {
      at_ = id;
      const Node& n = node(id);
      if (endsPipeline(n) || std::holds_alternative<TopK>(n)) {
        if (const auto* top = std::get_if<TopK>(&n)) {
          p.sorted = id;
          id = top->input;
          if (!endsPipeline(node(id))) fail("takes the rows of a node that ends a pipeline");
        }
        if (std::holds_alternative<HashBuild>(node(id))) fail("its rows are only for probes");
        p.source = nodes_[id.index].pipe;
        Pipe& from = pipes_[p.source];
        from.isRead = true;
        uses.push_back({p.source, Access::Read});
        p.after |= uint64_t{1} << p.source | from.after;
        p.rows = from.rowsOut;
        if (p.sorted.index != kNone) p.rows = std::min(p.rows, std::get<TopK>(node(p.sorted)).limit);
        chain_.push_back(id);
        break;
      }
      chain_.push_back(id);
      if (const auto* scan = std::get_if<Scan>(&n)) {
        if (scan->table >= tables_.size() || !tables_[scan->table].schema) fail("there is no such table");
        p.table = scan->table;
        p.rows = tables_[scan->table].rows;
        if (std::ranges::find(result_.inputs_, p.table, &Input::table) == result_.inputs_.end())
          result_.inputs_.push_back({p.table, tables_[p.table].schema, p.rows});
        break;
      }
      if (const auto* filter = std::get_if<Filter>(&n)) {
        id = filter->input;
      } else if (const auto* project = std::get_if<Project>(&n)) {
        id = project->input;
      } else if (const auto* probe = std::get_if<HashProbe>(&n)) {
        if (use(probe->build, Access::Read, probe->keys.count) == Duplicates::Keep && (probe->join == Join::Inner || probe->join == Join::Outer))
          matches = multiplySaturating(matches, std::max<uint64_t>(pipeOf(probe->build).rowsOut, 1));
        id = probe->input;
      } else {
        fail("its rows cannot be the input of another node");
      }
    }
    p.rowBound = multiplySaturating(p.rows, matches);
    p.rowsOut = p.rowBound;
    at_ = sink;
    if (const auto* join = std::get_if<GroupJoin>(&node(sink))) {
      if (use(*build, Access::Update, join->keys.count) == Duplicates::Keep) fail("needs a table with one entry for a key");
      p.rowsOut = pipeOf(*build).rowsOut;
      uses.push_back({number, Access::Write}); // the same entries as rows
    } else {
      uses.push_back({number, Access::Write});
      if (asSingle(node(sink))) p.rowsOut = 1;
      if (const auto* filling = std::get_if<HashBuild>(&node(sink))) {
        if (isDirect(node(sink)) && filling->duplicates == Duplicates::Keep) fail("several rows for a key need a hash table");
        if (!isDirect(node(sink)) && matches > 1) fail("a join can multiply its rows, so they have to be collected first");
      }
    }
    std::ranges::reverse(chain_.begin() + p.firstNode, chain_.end());
    p.nodeCount = static_cast<uint32_t>(chain_.size()) - p.firstNode;
    nodes_[sink.index].pipe = number;
    p.firstUse = firstUse, p.useCount = static_cast<uint32_t>(uses.size()) - firstUse;
    pipes_.push_back(p);
  }

  // ---- Types --------------------------------------------------------------------------------------

  /// Finds the types of all values that somebody needs, and so which ones these are.
  void resolveAll() {
    const Output& output = std::get<Output>(plan_.nodes[plan_.output.index]);
    at_ = plan_.output;
    if (output.columns.count == 0) fail("there are no columns");
    for (ColumnId c : items(plan_.columnLists, output.columns)) resolveResult(c, source_);
    if (std::holds_alternative<TopK>(node(output.input))) resolveOrder(output.input, source_);
    for (const Pipe& p : pipes_) {
      if (p.sorted.index != kNone) resolveOrder(p.sorted, pipes_[p.source].sink);
      for (NodeId id : chain(p)) {
        at_ = id;
        if (const auto* filter = std::get_if<Filter>(&node(id))) {
          for (ExprId e : items(plan_.exprLists, filter->predicates))
            if (const Type t = resolve(e).type; t.kind != Type::Kind::Bool) fail(std::format("a {} is not a condition", toString(t)));
        } else if (const auto* probe = std::get_if<HashProbe>(&node(id))) {
          for (ExprId e : items(plan_.exprLists, probe->keys)) resolveKey(e);
        }
      }
      at_ = p.sink;
      match(node(p.sink), Overloaded{[&](const Collect&) UMB_INLINE {}, [&](const auto& sink) UMB_INLINE {
                                       if constexpr (requires { sink.keys; })
                                         for (ExprId e : items(plan_.exprLists, sink.keys)) resolveKey(e);
                                     }});
    }
    for (uint32_t c = 0; c < columns_.size(); ++c) {
      if (columns_[c].state != State::Done) continue;
      NodeInfo& n = nodes_[plan_.columns[c].node.index];
      (n.firstColumn == kNone ? n.firstColumn : columns_[n.lastColumn].next) = c;
      n.lastColumn = c;
    }
  }
  void resolveResult(ColumnId id, NodeId from) {
    if (column(id).node != from) fail(std::format("column {} is not in the rows of node {}", id.index, from.index));
    resolve(id);
  }
  void resolveOrder(NodeId top, NodeId from) {
    at_ = top;
    for (const SortKey& k : items(plan_.sortKeys, std::get<TopK>(node(top)).order)) resolveResult(k.column, from);
  }
  /// A value that fits a register.
  const Info& resolveStored(ExprId id) {
    const Info& info = resolve(id);
    if (info.type.kind == Type::Kind::String) fail(std::format("a {} can only be used in a filter so far", toString(info.type)));
    return info;
  }
  const Info& resolveKey(ExprId id) {
    const Info& info = resolveStored(id);
    if (info.type.kind == Type::Kind::Text || info.type.kind == Type::Kind::Double) fail(std::format("a {} cannot be a key so far", toString(info.type)));
    return info;
  }

  void open(Info& info) {
    if (info.state == State::Open) fail("a value is computed from itself");
    if (++depth_ > kMaxDepth) fail("an expression is nested too deeply");
    info.state = State::Open;
  }
  void close(Info& info, uint32_t depth) {
    --depth_;
    info.depth = depth + 1;
    if (info.depth > kMaxDepth) fail("an expression is nested too deeply");
    info.state = State::Done;
  }

  const Info& resolve(ExprId id) {
    const Expr& expr = expression(id);
    Info& info = exprs_[id.index];
    if (info.state != State::Done) resolve(expr, info);
    return info;
  }
  void resolve(const Expr& expr, Info& info) {
    if (const auto* c = std::get_if<Constant>(&expr)) { // most expressions are one of these two, and need no care
      info.type = c->type, info.nullable = c->null, info.depth = 1, info.state = State::Done;
      if (c->type.kind == Type::Kind::Double) isDouble(info, {std::bit_cast<double>(c->raw[0]), std::bit_cast<double>(c->raw[0])});
      else if (!c->null && c->type.kind != Type::Kind::String) info.lo = info.hi = static_cast<int64_t>(c->raw[0]);
      return;
    }
    if (const auto* r = std::get_if<ColumnRef>(&expr)) {
      const Info& from = resolve(r->column); // which notices if it needs itself
      info.type = from.type, info.lo = from.lo, info.hi = from.hi, info.reals = from.reals, info.nullable = from.nullable, info.depth = from.depth;
      info.state = State::Done;
      return;
    }
    open(info);
    uint32_t depth = 0;
    const auto take = [&](const Info& from) { info.type = from.type, info.lo = from.lo, info.hi = from.hi, info.reals = from.reals, info.nullable = from.nullable, depth = from.depth; };
    const auto isCondition = [&] { info.type = typeOf<bool>(), info.lo = 0, info.hi = 1; };
    match(expr, Overloaded{
        [](const Constant&) UMB_INLINE {},
        [](const ColumnRef&) UMB_INLINE {},
        [&](const Binary& b) UMB_INLINE {
          const Info &x = resolve(b.a), &y = resolve(b.b);
          resolve(b, x, y, info);
          depth = std::max(x.depth, y.depth);
        },
        [&](const Unary& u) UMB_INLINE {
          const Info& x = resolve(u.a);
          take(x);
          const auto expect = [&](bool fits) {
            if (!fits) fail(std::format("there is no {} of a {}", u.op == UnaryOp::Not ? "opposite" : u.op == UnaryOp::Year ? "year" : "such form", toString(x.type)));
          };
          switch (u.op) {
          case UnaryOp::Not: expect(x.type.kind == Type::Kind::Bool), info.lo = 1 - x.hi, info.hi = 1 - x.lo; break;
          case UnaryOp::IsNull: isCondition(), info.nullable = false; break;
          case UnaryOp::ToDouble:
            expect(isWholeOrDecimal(x.type));
            isDouble(info, realsOf(static_cast<double>(x.lo), static_cast<double>(x.hi), x.type.scale));
            break;
          case UnaryOp::Rescale:
            expect(isWholeOrDecimal(x.type) && x.type.scale + u.amount <= 18 && u.amount <= 18);
            info.type = {.kind = Type::Kind::Decimal, .scale = static_cast<uint8_t>(x.type.scale + u.amount)};
            info.lo = multiply(x.lo, powerOfTen(u.amount)), info.hi = multiply(x.hi, powerOfTen(u.amount));
            limit(info);
            break;
          case UnaryOp::Year:
            expect(x.type.kind == Type::Kind::Date);
            if (x.hi - x.lo >= Int{kMaxMap} || x.lo < -700'000 || x.hi > 3'000'000) fail("the dates are too far from each other to know their years");
            info.type = typeOf<Dec<0>>();
            info.lo = yearOfDay(x.lo), info.hi = yearOfDay(x.hi);
            if (info.hi - info.lo > 250) fail("the dates are too far from each other to know their years");
            break;
          case UnaryOp::Days:
            expect(x.type.kind == Type::Kind::Date);
            info.type = typeOf<Dec<0>>();
            break;
          case UnaryOp::Floor:
          case UnaryOp::Ceiling:
          case UnaryOp::Round:
            expect(x.type.kind == Type::Kind::Double && u.amount <= 18);
            info.type = {.kind = Type::Kind::Decimal, .scale = static_cast<uint8_t>(u.amount)};
            info.lo = kSmallest, info.hi = kLargest;
            if (const auto range = wholesOf(u.op, x.reals, u.amount)) info.lo = range->first, info.hi = range->second;
            break;
          }
        },
        [&](const Case& c) UMB_INLINE {
          const Info &condition = resolve(c.condition), &x = resolve(c.then), &y = resolve(c.otherwise);
          if (condition.type.kind != Type::Kind::Bool) fail(std::format("a {} is not a condition", toString(condition.type)));
          if (x.type != y.type || x.type.kind == Type::Kind::String) fail(std::format("there is no choice between {} and {}", toString(x.type), toString(y.type)));
          const auto isNull = [&](ExprId e) { const auto* k = std::get_if<Constant>(&plan_.exprs[e.index]); return k && k->null; };
          take(isNull(c.then) ? y : x);
          if (!isNull(c.then) && !isNull(c.otherwise)) info.lo = std::min(x.lo, y.lo), info.hi = std::max(x.hi, y.hi), info.reals = plan::bothOf(x.reals, y.reals);
          info.nullable = x.nullable || y.nullable;
          depth = std::max({condition.depth, x.depth, y.depth});
        },
        [&](const Mapped& m) UMB_INLINE {
          const Info& x = resolve(m.value);
          take(x);
          const auto bytes = items(plan_.bytes, m.bytes);
          if (bytes.empty() || x.hi - x.lo >= Int{kMaxMap} || x.type.kind == Type::Kind::Double || x.type.kind == Type::Kind::String || x.type.kind == Type::Kind::Bool)
            fail(std::format("there is no map from a {}", toString(x.type)));
          const auto [lo, hi] = std::ranges::minmax(bytes);
          info.type = m.type, info.lo = lo, info.hi = hi;
          info.split = m.first > x.lo || m.first + static_cast<Int>(bytes.size()) <= x.hi;
          info.nullable |= info.split;
          if (info.split && hi == UINT8_MAX) fail("a map with gaps has no room for 255");
          if (m.type.kind == Type::Kind::Bool && hi > 1) fail("a condition is 0 or 1");
        },
        [&](const Translated& t) UMB_INLINE {
          const Info& x = resolve(t.value);
          take(x);
          const Translation& by = *t.by;
          const auto isNumbered = [](Type::Kind k) { return k == Type::Kind::Decimal || k == Type::Kind::Date || k == Type::Kind::Char || k == Type::Kind::Enum; };
          if (!isNumbered(x.type.kind) || !isNumbered(t.type.kind)) fail(std::format("there is no translation of a {} to a {}", toString(x.type), toString(t.type)));
          if (x.lo < by.first || x.hi - by.first + 1 >= static_cast<Int>(by.numbers.size())) fail("a translation does not have all values");
          info.type = t.type, info.lo = by.base, info.hi = Int{by.base} + by.largest;
        },
        [&](const TextTest& t) UMB_INLINE {
          const Info& x = resolve(t.column);
          if (x.type.kind != Type::Kind::Text || t.pattern >= plan_.patterns.size()) fail(std::format("a {} has no text to test", toString(x.type)));
          take(x);
          isCondition();
        },
        [&](const Scalar& s) UMB_INLINE {
          take(resolve(s.column));
          info.nullable = true;
        },
        [&](const Parameter& p) UMB_INLINE {
          if (p.type.kind == Type::Kind::String || p.type.kind == Type::Kind::Text) fail(std::format("there are no parameters of the type {}", toString(p.type)));
          info.type = p.type, info.nullable = p.nullable;
          if (p.type.kind == Type::Kind::Double) return isDouble(info);
          info.lo = std::max<Int>(p.lo, kSmallest), info.hi = p.hi;
          if (info.lo > info.hi) fail("a parameter has no value that it can take");
        }});
    close(info, depth);
  }

  static bool isWholeOrDecimal(const Type& t) { return t.kind == Type::Kind::Decimal || t.kind == Type::Kind::Count; }
  static void isDouble(Info& info, const Reals& reals = {}) { info.type = typeOf<double>(), info.lo = 0, info.hi = UINT64_MAX, info.reals = reals; }
  /// Numbers outside of 64 bits end the query, so no value has them.
  static void limit(Info& info) {
    info.overflows = info.lo < kSmallest || info.hi > kLargest;
    if (info.overflows) info.lo = std::clamp(info.lo, kSmallest, kLargest), info.hi = std::clamp(info.hi, kSmallest, kLargest);
  }
  static int64_t powerOfTen(uint32_t n) {
    int64_t p = 1;
    while (n--) p *= 10;
    return p;
  }
  static constexpr std::chrono::sys_days kFirstDay = std::chrono::year(1992) / 1 / 1;
  static int64_t yearOfDay(Int day) { return static_cast<int>(std::chrono::year_month_day(kFirstDay + std::chrono::days(static_cast<int>(day))).year()); }
  static Int firstDayOf(int64_t year) { return (std::chrono::sys_days(std::chrono::year(static_cast<int>(year)) / 1 / 1) - kFirstDay).count(); }

  void resolve(const Binary& b, const Info& x, const Info& y, Info& info) const {
    const auto refuse = [&] { fail(std::format("there is no {} {} {}", toString(x.type), nameOf(b.op), toString(y.type))); };
    const Type::Kind kind = x.type.kind;
    info.nullable = x.nullable || y.nullable;
    if (b.op >= BinaryOp::Less) {
      const bool connects = b.op >= BinaryOp::And;
      if (x.type != y.type || connects != (kind == Type::Kind::Bool) || kind == Type::Kind::Count || kind == Type::Kind::Text) refuse();
      const auto isConstant = [&](ExprId e) { return std::holds_alternative<Constant>(plan_.exprs[e.index]); };
      if (kind == Type::Kind::String && (b.op != BinaryOp::Equal || isConstant(b.a) || !isConstant(b.b)))
        fail("a string can only be equal to a constant so far");
      info.type = typeOf<bool>();
      info.lo = 0, info.hi = 1;
      return;
    }
    if (kind == Type::Kind::Double && y.type.kind == kind) {
      isDouble(info, realsOf(b.op, x.reals, y.reals));
      info.nullable |= b.op == BinaryOp::Div && y.reals.canBeZero();
      return;
    }
    if (kind != Type::Kind::Decimal || y.type.kind != Type::Kind::Decimal || b.op == BinaryOp::Div) refuse();
    const unsigned scale = b.op == BinaryOp::Mul ? x.type.scale + y.type.scale : x.type.scale;
    if ((b.op != BinaryOp::Mul && x.type.scale != y.type.scale) || scale > 18) refuse();
    info.type = {.kind = Type::Kind::Decimal, .scale = static_cast<uint8_t>(scale)};
    if (b.op == BinaryOp::Add) {
      info.lo = x.lo + y.lo, info.hi = x.hi + y.hi;
    } else if (b.op == BinaryOp::Sub) {
      info.lo = x.lo - y.hi, info.hi = x.hi - y.lo;
    } else if (x.lo >= 0 && y.lo >= 0) {
      info.lo = multiply(x.lo, y.lo), info.hi = multiply(x.hi, y.hi);
    } else {
      const Int corners[]{multiply(x.lo, y.lo), multiply(x.lo, y.hi), multiply(x.hi, y.lo), multiply(x.hi, y.hi)};
      info.lo = std::ranges::min(corners), info.hi = std::ranges::max(corners);
    }
    limit(info);
  }

  const Info& resolve(ColumnId id) {
    const Column& c = column(id);
    ColumnInfo& info = columns_[id.index];
    if (info.state != State::Done) resolve(c, id, info);
    return info;
  }
  void resolve(const Column& column, ColumnId id, ColumnInfo& info) {
    open(info);
    const Node& from = node(column.node);
    uint32_t depth = 0;
    const auto take = [&](const Info& other) {
      info.type = other.type, info.lo = other.lo, info.hi = other.hi, info.reals = other.reals, info.nullable = other.nullable, depth = other.depth;
    };
    const auto expect = [&](bool fits) {
      if (!fits) fail(std::format("column {} does not suit node {}, a {}", id.index, column.node.index, nameOf(from)));
    };
    match(column.value, Overloaded{
        [&](const TableColumn& c) UMB_INLINE {
          const auto* scan = std::get_if<Scan>(&from);
          expect(scan && scan->table < tables_.size() && tables_[scan->table].schema && c.index < tables_[scan->table].schema->columns.size());
          const ColumnSchema& schema = tables_[scan->table].schema->columns[c.index];
          info.type = schema.type, info.nullable = schema.nullable;
          if (schema.type.kind == Type::Kind::Text) {
            info.type.table = static_cast<uint16_t>(scan->table), info.type.column = static_cast<uint16_t>(c.index);
            info.lo = 0, info.hi = tables_[scan->table].rows ? tables_[scan->table].rows - 1 : 0;
          } else {
            info.lo = Int{schema.base} + std::max<uint64_t>(schema.min, schema.nullable), info.hi = Int{schema.base} + schema.max;
            if (info.hi < info.lo) info.hi = info.lo; // there are only nulls
          }
        },
        [&](const Computed& c) UMB_INLINE {
          expect(std::holds_alternative<Project>(from) || std::holds_alternative<HashBuild>(from) || std::holds_alternative<Collect>(from));
          take(resolveStored(c.value));
        },
        [&](const FromEntry& c) UMB_INLINE {
          const NodeId* build = nullptr;
          if (const auto* probe = std::get_if<HashProbe>(&from)) {
            build = &probe->build;
            expect(probe->join == Join::Inner || probe->join == Join::Outer);
          }
          if (const auto* join = std::get_if<GroupJoin>(&from)) build = &join->build;
          expect(build);
          const Column& kept = this->column(c.kept);
          const bool isKept = std::holds_alternative<Aggregated>(kept.value) || std::holds_alternative<GroupKey>(kept.value) ||
                              (std::holds_alternative<HashBuild>(node(*build)) ? std::holds_alternative<Computed>(kept.value) : std::holds_alternative<FromEntry>(kept.value));
          if (kept.node != *build || !isKept)
            fail(std::format("the entries of node {} do not keep column {}", build->index, c.kept.index));
          take(resolve(c.kept));
          if (const auto* probe = std::get_if<HashProbe>(&from)) info.nullable |= probe->join == Join::Outer;
        },
        [&](const Found&) UMB_INLINE {
          const auto* probe = std::get_if<HashProbe>(&from);
          expect(probe && probe->join == Join::Mark);
          info.type = typeOf<bool>(), info.lo = 0, info.hi = 1;
        },
        [&](const GroupKey& c) UMB_INLINE {
          const auto* aggregate = std::get_if<Aggregate>(&from);
          expect(aggregate && c.index < aggregate->keys.count);
          take(resolveKey(items(plan_.exprLists, aggregate->keys)[c.index]));
        },
        [&](const Aggregated& c) UMB_INLINE {
          expect(std::holds_alternative<Aggregate>(from) || std::holds_alternative<GroupJoin>(from));
          const uint64_t rows = pipeOf(column.node).rowBound;
          if (c.function == Function::CountRows) {
            info.type = typeOf<Count>(), info.hi = std::min<Int>(rows, kLargest);
            return;
          }
          const Info& x = resolveStored(c.argument);
          depth = x.depth;
          if (c.function == Function::Count) {
            info.type = typeOf<Count>(), info.hi = std::min<Int>(rows, kLargest);
            return;
          }
          info.nullable = x.nullable || asSingle(from);
          const bool isReal = x.type.kind == Type::Kind::Double;
          if (c.function == Function::Sum || c.function == Function::Average) {
            if (x.type.kind != Type::Kind::Decimal && !isReal) fail(std::format("only numbers have a sum or an average, not a {}", toString(x.type)));
            info.type = c.function == Function::Sum ? x.type : typeOf<double>();
            if (isReal || c.function == Function::Average) return isDouble(info);
            info.lo = multiply(std::min<Int>(x.lo, 0), rows), info.hi = multiply(std::max<Int>(x.hi, 0), rows);
            limit(info);
            return;
          }
          if (c.function != Function::Any && (isReal || x.type.kind == Type::Kind::Text || x.type.kind == Type::Kind::Bool))
            fail(std::format("there is no smallest or largest {} so far", toString(x.type)));
          info.type = x.type, info.lo = x.lo, info.hi = x.hi;
        }});
    close(info, depth);
  }

  // ---- What is available where --------------------------------------------------------------------

  /// Goes through a pipeline like `translate` and looks only whether it can work.
  void check(uint32_t number) {
    Pipe& p = pipes_[number];
    pass_ = number + 1;
    for (NodeId id : chain(p)) {
      at_ = id;
      if (const auto* filter = std::get_if<Filter>(&node(id)))
        for (ExprId e : items(plan_.exprLists, filter->predicates)) see(e);
      if (const auto* probe = std::get_if<HashProbe>(&node(id)))
        checkKeys(probe->keys, probe->build, probe->join != Join::Inner && probe->join != Join::Semi);
      if (std::holds_alternative<Project>(node(id))) forEachColumn(id, [&](const Column& c, ColumnInfo&) { see(std::get<Computed>(c.value).value); });
      nodes_[id.index].reachedIn = pass_;
    }
    at_ = p.sink;
    match(node(p.sink), Overloaded{
        [&](const HashBuild& build) UMB_INLINE {
          p.firstKey = static_cast<uint32_t>(keys_.size());
          for (ExprId e : items(plan_.exprLists, build.keys)) {
            see(e);
            const Info& info = exprs_[e.index];
            keys_.push_back({.lo = info.lo, .hi = info.hi, .type = info.type});
          }
          p.keyCount = build.keys.count;
          if (!p.keyCount) fail("there is no key");
          if (isDirect(node(p.sink))) {
            if (p.keyCount == 1) measure(p, items(plan_.exprLists, build.keys)[0]);
            countEntries(p);
          }
          forEachColumn(p.sink, [&](const Column& c, ColumnInfo&) { see(std::get<Computed>(c.value).value); });
        },
        [&](const Collect&) UMB_INLINE { forEachColumn(p.sink, [&](const Column& c, ColumnInfo&) { see(std::get<Computed>(c.value).value); }); },
        [&](const GroupJoin& join) UMB_INLINE {
          checkKeys(join.keys, join.build, false);
          nodes_[p.sink.index].reachedIn = pass_; // what the entry keeps can be aggregated, too
          collectAggregates(p);
        },
        [&](const Aggregate& aggregate) UMB_INLINE {
          checkGroups(p, aggregate);
          collectAggregates(p);
        },
        [](const auto&) UMB_INLINE {}});
  }

  void checkGroups(Pipe& p, const Aggregate& aggregate) {
    p.firstKey = static_cast<uint32_t>(keys_.size());
    p.keyCount = aggregate.keys.count;
    const bool array = aggregate.grouping == Grouping::Array;
    if (isDirect(node(p.sink))) {
      for (ExprId e : items(plan_.exprLists, aggregate.keys)) {
        see(e);
        const Info& info = exprs_[e.index];
        keys_.push_back({.lo = info.lo - info.nullable, .hi = info.hi, .type = info.type, .nulls = info.nullable});
      }
      if (p.keyCount == 1) measure(p, items(plan_.exprLists, aggregate.keys)[0]);
      return countEntries(p);
    }
    uint64_t packed = 1; // combinations of the keys in the last word so far
    for (ExprId e : items(plan_.exprLists, aggregate.keys)) {
      see(e);
      const Info& info = exprs_[e.index];
      KeyPart part{.lo = info.lo - info.nullable, .hi = info.hi, .type = info.type}; // the smallest one stands for null
      const Int width = part.hi - part.lo + 1;
      if (array) {
        if (width > Int{kMaxGroups} || (p.groups *= static_cast<uint64_t>(width)) > kMaxGroups) fail("the keys have too many values for an array of groups");
        part.width = static_cast<uint64_t>(width);
      } else {
        uint64_t both;
        if (width > kPowers) fail("a key takes more than 64 bits");
        if (width == kPowers || !p.words || __builtin_mul_overflow(packed, static_cast<uint64_t>(width), &both)) {
          ++p.words;
          both = width == kPowers ? UINT64_MAX : static_cast<uint64_t>(width);
        }
        packed = both;
        part.width = width == kPowers ? 0 : static_cast<uint64_t>(width);
        part.word = p.words - 1;
      }
      keys_.push_back(part);
    }
    if (p.words > 4) fail("the keys take too many bits");
    for (KeyPart& part : keys(p)) // one that has a word for itself can do with a simpler distance
      if (!array && std::ranges::count(keys(p), part.word, &KeyPart::word) == 1) part.width = 0, part.lo = part.lo < 0 ? part.lo : 0;
    if (p.groups > 1 || array) p.rowsOut = p.keyCount ? std::min(p.rowsOut, array ? p.groups : UINT64_MAX) : 1;
  }

  /// Finds out how many entries a direct table has.
  void countEntries(Pipe& p) {
    Int count = 1;
    for (KeyPart& part : keys(p)) {
      if (p.keyCount == 1 && part.lo > 0 && part.lo <= (part.hi - part.lo) / 8 + 64) part.lo = 0; // some more entries, but no subtraction
      const Int width = part.hi - part.lo + 1;
      count = multiply(count, width);
      part.width = static_cast<uint64_t>(std::min(width, kPowers - 1));
    }
    if (count > Int{kMaxEntries} && !p.isMeasured()) fail("the keys have too many values for a direct table");
    p.entries = static_cast<uint64_t>(std::min(count, kPowers - 1));
    p.rowsOut = std::min(p.rowsOut, p.entries);
  }
  /// If the key is how many rows an earlier pipeline has counted, or comes from a column whose largest value is only known
  /// with the data, the largest key is known before this pipeline begins.
  void measure(Pipe& p, ExprId id) {
    constexpr Int kFew = 1 << 12;
    if (keys(p)[0].hi - keys(p)[0].lo < kFew) return;
    // Whether all values are constants or come from the same counts or column. The rows with the counts have to be there.
    const auto fits = [&](auto&& self, ExprId e, bool rowsAreThere) -> bool {
      const auto fromColumn = [&](auto&& again, ColumnId id, bool near) -> bool {
        const Column& c = plan_.columns[id.index];
        return match(c.value, Overloaded{
            [&](const TableColumn& t) UMB_INLINE {
              const uint32_t table = std::get<Scan>(node(c.node)).table;
              if (!tables_[table].largest || tables_[table].schema->columns[t.index].base > 0) return false;
              if (p.measured.index != kNone || (p.ofTable != kNone && (p.ofTable != table || p.ofColumn != t.index))) return false;
              p.ofTable = table, p.ofColumn = t.index;
              return true;
            },
            [&](const Computed& x) UMB_INLINE { return self(self, x.value, near && std::holds_alternative<Project>(node(c.node))); },
            [&](const FromEntry& x) UMB_INLINE { return again(again, x.kept, near && std::holds_alternative<Aggregated>(plan_.columns[x.kept.index].value)); },
            [&](const GroupKey& k) UMB_INLINE { return self(self, items(plan_.exprLists, std::get<Aggregate>(node(c.node)).keys)[k.index], false); },
            [&](const Aggregated& a) UMB_INLINE {
              if (a.function == Function::Min || a.function == Function::Max || a.function == Function::Any) return self(self, a.argument, false);
              if (!near || (a.function != Function::Count && a.function != Function::CountRows)) return false;
              if (p.ofTable != kNone || (p.measured.index != kNone && p.measured != id)) return false;
              p.measured = id;
              return true;
            },
            [](const Found&) UMB_INLINE { return false; }});
      };
      return match(plan_.exprs[e.index], Overloaded{
          [&](const Constant& c) UMB_INLINE {
            p.atLeast = std::max(p.atLeast, c.null ? 0 : c.raw[0]);
            return c.null || static_cast<int64_t>(c.raw[0]) >= 0;
          },
          [&](const ColumnRef& r) UMB_INLINE { return fromColumn(fromColumn, r.column, rowsAreThere); },
          [&](const Unary& u) UMB_INLINE { return u.op == UnaryOp::Rescale && !u.amount && self(self, u.a, rowsAreThere); },
          [&](const Case& c) UMB_INLINE { return self(self, c.then, rowsAreThere) && self(self, c.otherwise, rowsAreThere); },
          [](const auto&) UMB_INLINE { return false; }});
    };
    if (!fits(fits, id, true)) p.measured = {kNone}, p.ofTable = kNone;
  }

  void checkKeys(List<ExprId> list, NodeId build, bool keepsNulls) {
    build = tableOf(build);
    Pipe& filling = pipeOf(build);
    const auto parts = keys(filling);
    const auto mine = items(plan_.exprLists, list);
    for (size_t i = 0; i < mine.size(); ++i) {
      see(mine[i]);
      const Info& info = exprs_[mine[i].index];
      KeyPart& part = parts[i];
      if (info.type != part.type)
        fail(std::format("looks for a {} in a table with a {} (node {})", toString(info.type), toString(part.type), build.index));
      if (isDirect(node(build))) continue; // which has no entries for other keys
      part.lo = std::min(part.lo, info.lo), part.hi = std::max(part.hi, info.hi);
      filling.noKey |= keepsNulls && info.nullable;
    }
  }

  /// Finds out what the groups have to keep for their columns.
  void collectAggregates(Pipe& p) {
    p.firstState = static_cast<uint32_t>(states_.size());
    const Node& sink = node(p.sink);
    const auto stateOf = [&](Kind kind, ExprId argument) { // an average and a sum of the same values share it
      uint32_t& last = exprs_[argument.index].lastState;
      for (uint32_t i = last; i != kNone && i >= p.firstState; i = states_[i].next)
        if (states_[i].kind == kind) return i;
      states_.push_back({kind, argument, formOf(kind, exprs_[argument.index], p.rowBound), {}});
      states_.back().next = std::exchange(last, static_cast<uint32_t>(states_.size() - 1));
      return last;
    };
    const bool direct = isDirect(sink);
    const bool copies = !asSingle(sink) && !asArray(sink) && !std::holds_alternative<GroupJoin>(sink); // keeps any value as it is
    bool needsRows = !copies;
    forEachColumn(p.sink, [&](const Column& c, ColumnInfo& info) {
      const auto* a = std::get_if<Aggregated>(&c.value);
      if (!a) return;
      if (a->function == Function::CountRows) return void((needsRows = true, info.count = kRows));
      see(a->argument);
      const Info& x = exprs_[a->argument.index];
      if (a->function == Function::Sum || a->function == Function::Average) info.aggregate = stateOf(Kind::Sum, a->argument);
      if (a->function == Function::Min) info.aggregate = stateOf(Kind::Min, a->argument);
      if (a->function == Function::Max || a->function == Function::Any) {
        const bool any = a->function == Function::Any && copies;
        if (!any && (x.type.kind == Type::Kind::Double || x.type.kind == Type::Kind::Text || x.type.kind == Type::Kind::Bool)) fail(std::format("cannot keep a {} here", toString(x.type)));
        info.aggregate = stateOf(any ? Kind::Any : Kind::Max, a->argument);
      }
      const bool counts = a->function == Function::Count || a->function == Function::Average || (a->function == Function::Sum && (x.nullable || asSingle(sink)));
      if (!counts) return;
      if (x.nullable) info.count = stateOf(Kind::Values, a->argument);
      else needsRows = true, info.count = kRows;
    });
    const auto isPositive = [&](const State_& s) { // as soon as there is a row
      const Info& x = exprs_[s.argument.index];
      return !x.nullable && (s.kind == Kind::Min || s.kind == Kind::Max || (s.kind == Kind::Sum && s.form == Form::Plain && x.lo > 0));
    };
    if (direct && !needsRows) needsRows = std::none_of(states_.begin() + p.firstState, states_.end(), isPositive);
    if (needsRows) {
      p.count = static_cast<uint32_t>(states_.size());
      states_.push_back({.kind = Kind::Rows, .argument = {}, .field = {}});
    }
    p.stateCount = static_cast<uint32_t>(states_.size()) - p.firstState;
    if (const auto* join = std::get_if<GroupJoin>(&sink); join && join->own) {
      if (!isDirect(node(join->build))) fail("only the entries of a direct table can have sums of each worker");
      size_t count = 0;
      for (State_& s : states(p)) s.own = (s.kind == Kind::Rows || s.kind == Kind::Values || (s.kind == Kind::Sum && s.form == Form::Plain)) && count++ < kMaxLocal;
    }
    if (!direct) return;
    p.presence = needsRows ? p.count : static_cast<uint32_t>(std::find_if(states_.begin() + p.firstState, states_.end(), isPositive) - states_.begin());
    const bool local = std::get<Aggregate>(sink).grouping == Grouping::Local;
    if (local && p.stateCount > kMaxLocal) fail("a worker has not so many sums of its own");
    for (const State_& s : states(p)) {
      if (local && (s.kind == Kind::Min || s.kind == Kind::Max || s.kind == Kind::Any || s.form != Form::Plain)) fail("a worker can only have counts and sums of its own that are never negative");
      if (s.form == Form::Real) fail("workers cannot share a sum of doubles");
    }
  }
  const State_& countOf(const Pipe& p, const ColumnInfo& info) const { return states_[info.count == kRows ? p.count : info.count]; }
  /// How to add up values of this argument so that the sum is right for sure.
  static Form formOf(Kind kind, const Info& x, uint64_t rows) {
    if (kind != Kind::Sum) return Form::Plain;
    if (x.type.kind == Type::Kind::Double) return Form::Real;
    if (multiply(std::max(x.hi, -x.lo), rows) > kLargest) return Form::Wide;
    return x.lo < 0 ? Form::Wrapping : Form::Plain;
  }

  void see(ExprId id) {
    if (std::exchange(exprs_[id.index].seenIn, pass_) == pass_) return;
    match(plan_.exprs[id.index], Overloaded{
        [](const Constant&) UMB_INLINE {},
        [&](const ColumnRef& r) UMB_INLINE { see(r.column); },
        [&](const Binary& b) UMB_INLINE { see(b.a), see(b.b); },
        [&](const Unary& u) UMB_INLINE { see(u.a); },
        [&](const Case& c) UMB_INLINE { see(c.condition), see(c.then), see(c.otherwise); },
        [&](const Mapped& m) UMB_INLINE { see(m.value); },
        [&](const Translated& t) UMB_INLINE { see(t.value); },
        [&](const TextTest& t) UMB_INLINE {
          see(t.column);
          if (!std::holds_alternative<Scan>(node(plan_.columns[t.column.index].node))) fail("text can only be tested where its table is scanned");
        },
        [&](const Scalar& s) UMB_INLINE {
          const uint32_t made = nodes_[plan_.columns[s.column.index].node.index].pipe;
          const uint32_t here = (pass_ - 1) % static_cast<uint32_t>(pipes_.size());
          if (made >= here) fail("needs a value that is not there yet");
          pipes_[here].after |= uint64_t{1} << made | pipes_[made].after;
        },
        [&](const Parameter& p) UMB_INLINE {
          if (!std::ranges::contains(result_.bounds_, id.index, &CompiledPlan::Bound::expression)) result_.bounds_.push_back({.expression = id.index, .parameter = p, .slot = {}, .base = 0});
        }});
  }
  void see(ColumnId id) const {
    const Column& c = plan_.columns[id.index];
    const bool own = c.node == at_ && std::holds_alternative<Aggregated>(c.value); // what the sink itself computes
    if (nodes_[c.node.index].reachedIn != pass_ || own) fail(std::format("column {} of node {} is not available here", id.index, c.node.index));
  }

  // ---- Layouts ------------------------------------------------------------------------------------

  void layOut() {
    bool arrays = false;
    for (CompiledPlan::Bound& b : result_.bounds_) {
      const Info& info = exprs_[b.expression];
      b.slot = result_.layout_.addBlock(sizeof(uint64_t));
      b.base = static_cast<uint64_t>(encodingOf(info).base);
    }
    for (Pipe& p : pipes_) {
      at_ = p.sink;
      if (isDirect(node(p.sink))) {
        layOutDirect(p);
        continue;
      }
      match(node(p.sink), Overloaded{[&](const HashBuild& build) UMB_INLINE { layOutEntry(p, build); },
                                     [&](const Collect&) UMB_INLINE { layOutRows(p); },
                                     [&](const Aggregate& a) UMB_INLINE {
                                       if (!a.keys.count) layOutStates(p, result_.layout_);
                                       else if (a.grouping == Grouping::Array) arrays = true;
                                       else layOutRows(p);
                                     },
                                     [](const auto&) UMB_INLINE {}});
    }
    for (Pipe& p : pipes_)
      if (p.scalar && std::holds_alternative<Collect>(node(p.sink))) p.single = result_.layout_.addBlock(p.rowBytes);
    if (arrays) // behind all others, which code reaches by their offsets
      for (Pipe& p : pipes_)
        if (at_ = p.sink, asArray(node(p.sink))) layOutGroups(p);
    result_.layout_.freeze();
    for (Pipe& p : pipes_) p.fields = fieldsOf(p);
    planReserves();
    planReleases();
    planFinishes();
  }

  Encoding encodingOf(const Info& info, bool optional = false) const {
    Encoding e;
    e.nullable = info.nullable || optional;
    e.base = e.nullable ? info.lo - 1 : std::min<Int>(info.lo, 0);
    if (info.type.kind == Type::Kind::Double) return e; // null is a pattern that no result has
    if (info.hi - e.base >= kPowers) fail("a value takes more than 64 bits");
    e.bytes = bytesFor(static_cast<uint64_t>(info.hi - e.base));
    return e;
  }

  void layOutEntry(Pipe& p, const HashBuild& build) {
    const auto parts = keys(p);
    Int combinations = 1;
    for (KeyPart& part : parts) {
      if (parts.size() == 1) part.lo = p.noKey ? part.lo - 1 : std::min<Int>(part.lo, 0);
      const Int width = part.hi - part.lo + 1;
      combinations = multiply(combinations, width);
      part.width = static_cast<uint64_t>(width);
    }
    if (parts.size() > 1) combinations += p.noKey;
    if (combinations > kPowers) fail("the keys take more than 64 bits");
    p.wide = combinations > Int{UINT32_MAX} + 1;

    Layout entry(&result_.memory_);
    const uint8_t keyBytes = p.wide ? sizeof(uint64_t) : sizeof(uint32_t);
    entry.addField(sizeof(EntryHeader::next), alignof(EntryHeader));
    p.key = entry.addField(keyBytes, alignof(EntryHeader));
    const auto isKey = [&](const Column& c) { return parts.size() == 1 && std::get<Computed>(c.value).value == items(plan_.exprLists, build.keys)[0]; };
    forEachColumn(p.sink, [&](const Column& c, ColumnInfo& info) {
      info.encoding = encodingOf(info);
      if (isKey(c)) info.encoding = {parts[0].lo, keyBytes, false}, info.field = p.key;
    });
    // In this order, small fields can share a word with the key.
    for (uint32_t bytes : {4, 2, 1, 8})
      forEachColumn(p.sink, [&](const Column& c, ColumnInfo& info) {
        if (!isKey(c) && info.encoding.bytes == bytes) info.field = entry.addField(bytes, bytes);
      });
    if (Pipe* const join = groupJoinOf(p)) layOutStates(*join, entry);
    const Repeated repeated = build.duplicates == Duplicates::Refuse ? Repeated::Fails : build.duplicates == Duplicates::Keep ? Repeated::Stays : Repeated::IsDropped;
    p.hashed = result_.layout_.addHashTable(std::move(entry), keyBytes, repeated);
  }

  /// The pipeline that aggregates into the entries, if there is one.
  Pipe* groupJoinOf(Pipe& p) {
    Pipe* found = nullptr;
    for (Pipe& other : pipes_)
      if (const auto* join = std::get_if<GroupJoin>(&node(other.sink)); join && join->build == p.sink) {
        if (found) fail("two group joins cannot use the same table");
        found = &other;
      }
    return found;
  }

  /// A table that has an entry for each combination of keys, which starts as zero.
  void layOutDirect(Pipe& p) {
    Layout entry(&result_.memory_);
    const auto* build = std::get_if<HashBuild>(&node(p.sink));
    const auto keyExprs = items(plan_.exprLists, build ? build->keys : std::get<Aggregate>(node(p.sink)).keys);
    Pipe* const join = build ? groupJoinOf(p) : nullptr;
    layOutStates(join ? *join : p, entry);
    for (State_& s : states(p))
      if (s.kind == Kind::Any) s.bytes = encodingOf(exprs_[s.argument.index]).bytes;
    const bool isRead = p.isRead || (join && join->isRead);
    ColumnInfo* smallest = nullptr; // that can tell whether there is an entry
    forEachColumn(p.sink, [&](const Column& c, ColumnInfo& info) {
      if (std::holds_alternative<Aggregated>(c.value)) return;
      if (const auto* key = std::get_if<GroupKey>(&c.value)) {
        info.key = key->index;
        const KeyPart& part = keys(p)[key->index];
        info.encoding = {part.lo, bytesFor(part.width - 1), part.nulls};
        return;
      }
      for (uint32_t i = 0; i < keyExprs.size(); ++i)
        if (keyExprs[i] == std::get<Computed>(c.value).value) info.key = i;
      info.encoding = encodingOf(info);
      if (info.key != kNone && !isRead) return;
      if (build->duplicates == Duplicates::Drop && info.key == kNone) fail("rows with the same key could differ in what the entries keep");
      if (info.nullable || info.type.kind == Type::Kind::Double || info.hi - info.lo + 1 >= kPowers) return;
      if (!smallest || info.encoding.bytes < smallest->encoding.bytes) smallest = &info;
    });
    if (smallest) smallest->encoding = {smallest->lo - 1, bytesFor(static_cast<uint64_t>(smallest->hi - smallest->lo + 1)), false};
    for (uint32_t bytes : {8, 4, 2, 1}) {
      forEachColumn(p.sink, [&](const Column& c, ColumnInfo& info) {
        if (!std::holds_alternative<Aggregated>(c.value) && (info.key == kNone || isRead) && info.encoding.bytes == bytes) info.field = entry.addField(bytes, bytes);
      });
      for (State_& s : states(p))
        if (s.kind == Kind::Any && s.bytes == bytes) s.field = entry.addField(bytes, bytes);
    }
    if (!build) {
      const State_& s = states_[p.presence];
      p.present = s.field;
      if (s.kind == Kind::Rows) p.presentLargest = std::min<uint64_t>(p.rowBound, INT64_MAX);
      else if (const Info& x = exprs_[s.argument.index]; s.kind == Kind::Sum) p.presentLargest = static_cast<uint64_t>(multiply(x.hi, p.rowBound));
      else p.presentLargest = static_cast<uint64_t>(x.hi - x.lo + 1);
    } else if (smallest) p.present = smallest->field, p.presentBytes = smallest->encoding.bytes, p.presentLargest = static_cast<uint64_t>(smallest->hi - smallest->encoding.base);
    else p.present = entry.addField(1, 1), p.presentBytes = 1;
    entry.freeze();
    if (!p.isMeasured() && multiplySaturating(p.entries, entry.stride()) > memoryLimit() / 2) fail("the keys have too many values for a direct table");
    p.direct = result_.layout_.addDense(std::move(entry), p.entries);
  }

  template <class L>
  void layOutStates(Pipe& p, L& layout) {
    for (State_& s : states(p)) {
      if (s.kind == Kind::Any) continue;
      s.bytes = s.form == Form::Wide ? 16 : 8;
      s.field = layout.addAggregate(s.kind == Kind::Min || s.kind == Kind::Max ? kMaximum
                                    : s.form == Form::Wrapping                 ? kWrappingAddition
                                    : s.form == Form::Wide                     ? kWideAddition
                                    : s.form == Form::Real                     ? kFloatAddition
                                                                               : kAddition,
                                    s.bytes);
    }
  }

  void layOutGroups(Pipe& p) {
    Layout group(&result_.memory_);
    layOutStates(p, group);
    if (p.isRead)
      forEachColumn(p.sink, [&](const Column& c, ColumnInfo& info) {
        const auto* key = std::get_if<GroupKey>(&c.value);
        if (!key) return;
        info.encoding = {keys(p)[key->index].lo, sizeof(uint64_t), info.nullable};
        info.field = group.addAggregate(kMaximum); // all workers have zero there, and `finish` sets it
      });
    // A power of two, so that a shift finds the group.
    group.freeze(static_cast<uint32_t>(std::min<size_t>(std::bit_ceil(size_t{group.bytesSoFar()}), kCacheLine)));
    p.array = result_.layout_.groups(std::move(group), p.groups);
  }

  /// Rows of a Collect, or groups that are found by a hash.
  void layOutRows(Pipe& p) {
    Layout row(&result_.memory_);
    std::array<Handle, 4> words;
    if (p.words) row.addField(kGroupKeysAt, alignof(uint64_t));
    for (uint32_t i = 0; i < p.words; ++i) words[i] = row.addField(sizeof(uint64_t), alignof(uint64_t));
    layOutStates(p, row);
    forEachColumn(p.sink, [&](const Column& c, ColumnInfo& info) {
      info.encoding = encodingOf(info, p.scalar);
      if (p.scalar) info.encoding.bytes = sizeof(uint64_t); // parameters have this size
      if (const auto* key = std::get_if<GroupKey>(&c.value))
        if (const KeyPart& part = keys(p)[key->index]; !part.width) info.encoding = {part.lo, sizeof(uint64_t), info.nullable}, info.field = words[part.word];
    });
    for (State_& s : states(p))
      if (s.kind == Kind::Any) s.bytes = encodingOf(exprs_[s.argument.index]).bytes;
    for (uint32_t bytes : {8, 4, 2, 1}) {
      forEachColumn(p.sink, [&](const Column& c, ColumnInfo& info) {
        const auto* key = std::get_if<GroupKey>(&c.value);
        if ((std::holds_alternative<Computed>(c.value) || (key && keys(p)[key->index].width)) && info.encoding.bytes == bytes) info.field = row.addField(bytes, bytes);
      });
      for (State_& s : states(p))
        if (s.kind == Kind::Any && s.bytes == bytes) s.field = row.addField(bytes, bytes);
    }
    if (!row.bytesSoFar()) row.addField(sizeof(uint64_t), alignof(uint64_t));
    row.freeze(alignof(uint64_t));
    p.rowBytes = row.stride();
    p.store = result_.layout_.addRows(std::move(row));
  }

  void planReserves() {
    for (uint32_t number = 0; number < pipes_.size(); ++number) {
      const Pipe& p = pipes_[number];
      if (!isDirect(node(p.sink))) continue;
      const StateLayout::Dense& table = result_.layout_[p.direct];
      Reserve r{number, p.direct, table.entry.stride(), p.entries};
      if (p.isMeasured()) r.atLeast = p.atLeast, r.more = static_cast<uint64_t>(1 - keys(p)[0].lo);
      if (p.ofTable != kNone) {
        r.by = CompiledPlan::Reserve::By::Column;
        r.from = p.ofTable, r.field = p.ofColumn;
      } else if (p.isMeasured()) {
        const Pipe& from = pipeOf(plan_.columns[p.measured.index].node);
        r.by = CompiledPlan::Reserve::By::Rows;
        r.source = sourceOf(from);
        r.field = offsetOf(from, countOf(from, columns_[p.measured.index]).field);
      }
      result_.reserves_.push_back(r);
    }
  }

  /// The result reads the last rows. All others go when the last pipeline that needs them is done.
  void planReleases() {
    for (uint32_t number = 0; number < pipes_.size(); ++number) {
      const Pipe& p = pipes_[number];
      const Node& sink = node(p.sink);
      const auto* join = std::get_if<GroupJoin>(&node(source_));
      if (p.sink == source_ || (join && join->build == p.sink)) continue;
      if (asSingle(sink) || asArray(sink) || std::holds_alternative<GroupJoin>(sink)) continue;
      const auto kind = isDirect(sink) ? Release::Kind::Direct : std::holds_alternative<HashBuild>(sink) ? Release::Kind::Hashed : Release::Kind::Rows;
      uint32_t last = number;
      for (uint32_t i = 0; i < pipes_.size(); ++i) {
        for (const TableUse& use : std::span(result_.uses_).subspan(pipes_[i].firstUse, pipes_[i].useCount)) {
          if (use.table == number) last = std::max(last, i);
          // The rows of a group join are the entries of its table.
          if (const auto* j = std::get_if<GroupJoin>(&node(pipes_[use.table].sink)); j && j->build == p.sink) last = std::max(last, i);
        }
      }
      result_.releases_.push_back({last, number, kind, p.hashed, p.store, p.direct});
    }
  }

  void planFinishes() {
    for (uint32_t number = 0; number < pipes_.size(); ++number) {
      const Pipe& p = pipes_[number];
      if (p.isRead && asArray(node(p.sink))) {
        const StateLayout::Groups& groups = result_.layout_[p.array];
        forEachColumn(p.sink, [&](const Column& c, ColumnInfo& info) {
          const auto* key = std::get_if<GroupKey>(&c.value);
          if (!key) return;
          Finish f{number, Finish::Kind::Key, groups.offset, groups.group.stride(), groups.count, groups.group.offsetOf(info.field)};
          f.width = keys(p)[key->index].width;
          for (const KeyPart& below : keys(p).subspan(key->index + 1)) f.below *= below.width;
          result_.finishes_.push_back(f);
        });
      }
      if (p.isRead && isDirect(node(p.sink))) { // an Aggregate; a HashBuild stores its keys
        const StateLayout::Dense& table = result_.layout_[p.direct];
        forEachColumn(p.sink, [&](const Column&, ColumnInfo& info) {
          if (info.key == kNone) return;
          Finish f{number, Finish::Kind::DirectKey, table.offset, table.entry.stride(), 0, table.entry.offsetOf(info.field)};
          f.width = keys(p)[info.key].width, f.bytes = info.encoding.bytes;
          for (const KeyPart& below : keys(p).subspan(info.key + 1)) f.below *= below.width;
          result_.finishes_.push_back(f);
        });
      }
      if (p.scalar && std::holds_alternative<Collect>(node(p.sink))) {
        const StateLayout::Rows& rows = result_.layout_[p.store];
        result_.finishes_.push_back({number, Finish::Kind::Single, rows.offset, rows.row.stride(), 0, result_.layout_.offsetOf(p.single)});
      }
    }
  }

  // ---- The result ---------------------------------------------------------------------------------

  void planOutput() {
    OutputStep& out = result_.output_;
    at_ = plan_.output;
    const Output& output = std::get<Output>(plan_.nodes[plan_.output.index]);
    const Pipe& p = pipeOf(source_);
    out.source = sourceOf(p);
    const auto columns = items(plan_.columnLists, output.columns);
    out.types.reserve(columns.size());
    out.columns.reserve(columns.size());
    for (ColumnId c : columns) {
      out.types.push_back(columns_[c.index].type);
      out.columns.push_back(fieldOf(p, c));
    }
    if (std::holds_alternative<TopK>(node(output.input))) planOrder(out, p, output.input);
  }

  /// The rows that another pipeline leaves, as the input of this one.
  uint32_t planSource(const Pipe& p) {
    OutputStep& step = result_.sources_.emplace_back(&result_.memory_);
    step.source = sourceOf(pipes_[p.source]);
    if (p.sorted.index != kNone) planOrder(step, pipes_[p.source], p.sorted);
    return static_cast<uint32_t>(result_.sources_.size() - 1);
  }
  void planOrder(OutputStep& step, const Pipe& p, NodeId id) const {
    const TopK& top = std::get<TopK>(node(id));
    if (top.limit != TopK::kAll) step.limit = top.limit;
    step.skip = top.skip;
    if (top.skip && !step.limit) step.limit = TopK::kAll;
    step.order.reserve(top.order.count);
    for (const SortKey& k : items(plan_.sortKeys, top.order)) step.order.push_back({fieldOf(p, k.column), k.descending, k.nullsFirst});
  }

  RowSource sourceOf(const Pipe& p) const {
    RowSource s;
    const StateLayout& layout = result_.layout_;
    const auto dense = [&](const Pipe& table, const State_& rows) { s = {RowSource::Kind::Dense, layout[table.direct].offset, layout[table.direct].entry.stride(), 0, offsetOf(p, rows.field)}; };
    if (isDirect(node(p.sink))) {
      dense(p, states_[p.presence]);
      return s;
    }
    match(node(p.sink), Overloaded{[&](const GroupJoin& join) UMB_INLINE {
                                     const Pipe& table = pipeOf(join.build);
                                     if (isDirect(node(join.build))) return dense(table, states_[p.count]);
                                     s.kind = RowSource::Kind::Entries;
                                     s.offset = layout[table.hashed].offset;
                                     s.rowsAt = offsetOf(p, states_[p.count].field);
                                   },
                                   [&](const Aggregate& a) UMB_INLINE {
                                     if (!a.keys.count) return;
                                     if (a.grouping == Grouping::Array) {
                                       const StateLayout::Groups& groups = layout[p.array];
                                       s = {RowSource::Kind::Groups, groups.offset, groups.group.stride(), groups.count, groups.group.offsetOf(states_[p.count].field)};
                                     } else {
                                       s.kind = RowSource::Kind::Rows, s.offset = layout[p.store].offset;
                                     }
                                   },
                                   [&](const auto&) UMB_INLINE { s.kind = RowSource::Kind::Rows, s.offset = layout[p.store].offset; }});
    return s;
  }

  const Layout* fieldsOf(const Pipe& p) const {
    const StateLayout& layout = result_.layout_;
    if (isDirect(node(p.sink))) return &layout[p.direct].entry;
    return match(node(p.sink), Overloaded{[&](const GroupJoin& join) UMB_INLINE -> const Layout* {
                                            const Pipe& table = pipeOf(join.build);
                                            return isDirect(node(join.build)) ? &layout[table.direct].entry : &layout[table.hashed].entry;
                                          },
                                          [&](const HashBuild&) UMB_INLINE -> const Layout* { return &layout[p.hashed].entry; },
                                          [&](const Aggregate& a) UMB_INLINE -> const Layout* {
                                            if (!a.keys.count) return nullptr;
                                            return a.grouping == Grouping::Array ? &layout[p.array].group : &layout[p.store].row;
                                          },
                                          [&](const auto&) UMB_INLINE -> const Layout* { return &layout[p.store].row; }});
  }
  /// Where a field lies in a row of this pipeline: in the group, in the entry or, if it is a single one, in the state.
  uint32_t offsetOf(const Pipe& p, const Handle& field) const { return p.fields ? p.fields->offsetOf(field) : result_.layout_.offsetOf(field); }

  OutputStep::Field fieldOf(const Pipe& p, ColumnId id) const {
    const ColumnInfo& info = columns_[id.index];
    OutputStep::Field field;
    field.type = info.type;
    const auto stored = [&](const Pipe& from, const Encoding& e, const Handle& handle) {
      field.bytes = e.bytes, field.nullable = e.nullable, field.base = static_cast<int64_t>(e.base), field.offset = offsetOf(from, handle);
    };
    const auto byPosition = [&](const Pipe& from, uint32_t key) {
      field.kind = OutputStep::Field::Kind::GroupKey;
      field.nullable = info.nullable;
      field.base = static_cast<int64_t>(keys(from)[key].lo);
      field.width = keys(from)[key].width;
      for (const KeyPart& below : keys(from).subspan(key + 1)) field.below *= below.width;
    };
    match(plan_.columns[id.index].value, Overloaded{
        [&](const Aggregated& c) UMB_INLINE {
          const auto count = [&] { return offsetOf(p, countOf(p, info).field); };
          if (c.function == Function::CountRows || c.function == Function::Count) {
            field.offset = count();
            return;
          }
          const State_& s = states_[info.aggregate];
          const Info& x = exprs_[s.argument.index];
          field.offset = offsetOf(p, s.field);
          switch (s.kind) {
          case Kind::Any: return stored(p, encodingOf(x), s.field);
          case Kind::Max: field.base = static_cast<int64_t>(x.lo - 1), field.nullable = info.nullable; return;
          case Kind::Min: field.kind = OutputStep::Field::Kind::Negated, field.base = static_cast<int64_t>(x.hi + 1), field.nullable = info.nullable; return;
          default: break;
          }
          if (info.count != kNone) field.countAt = count();
          if (c.function == Function::Average) {
            field.kind = OutputStep::Field::Kind::Average;
            field.bytes = s.bytes;
            field.real = s.form == Form::Real;
            field.unit = field.real ? 1 : static_cast<double>(powerOfTen(x.type.scale));
          } else if (s.form == Form::Wide) {
            field.kind = OutputStep::Field::Kind::Wide;
          }
        },
        [&](const GroupKey& c) UMB_INLINE {
          if (!asArray(node(p.sink)) && !isDirect(node(p.sink))) return stored(p, info.encoding, info.field);
          byPosition(p, c.index);
        },
        [&](const FromEntry& c) UMB_INLINE {
          const Pipe& from = pipeOf(plan_.columns[c.kept.index].node);
          const ColumnInfo& kept = columns_[c.kept.index];
          if (kept.key != kNone && !p.isRead) return byPosition(from, kept.key);
          stored(from, kept.encoding, kept.field);
        },
        [&](const Computed&) UMB_INLINE { stored(p, info.encoding, info.field); },
        [](const auto&) UMB_INLINE {}});
    return field;
  }

  // ---- Code ---------------------------------------------------------------------------------------

  /// Room in the frame for the accesses to tables and for the sums that have no groups.
  uint32_t headBytes(uint32_t number) const {
    const Pipe& p = pipes_[number];
    const size_t needed = p.useCount * std::max(sizeof(HashTableAccess), sizeof(RowAccess)) + p.stateCount * 2 * sizeof(uint64_t);
    if (needed <= ir::Function::kHeadBytes) return ir::Function::kHeadBytes;
    return static_cast<uint32_t>(std::min<size_t>(std::bit_ceil(needed), ir::Function::kMaxHeadBytes));
  }

  void translate(uint32_t number, ir::Function& fn) {
    const Pipe& p = pipes_[number];
    pass_ = static_cast<uint32_t>(pipes_.size()) + number + 1;
    fn_ = &fn;
    filtersText_ = true;
    derived_ = p.table == kNone ? 1 : static_cast<uint32_t>(tables_[p.table].schema->columns.size());
    for (NodeId id : chain(p)) {
      at_ = id;
      if (const auto* filter = std::get_if<Filter>(&node(id))) {
        predicates_.clear();
        for (ExprId e : items(plan_.exprLists, filter->predicates)) addPredicate(e, true);
        fn.filter(predicates_);
      } else if (const auto* probe = std::get_if<HashProbe>(&node(id))) {
        translate(id, *probe);
      } else if (endsPipeline(node(id))) { // whose rows these are
        nodes_[id.index].entry = fn.load(0, sizeof(uint64_t), {0, UINT64_MAX});
        nodes_[id.index].present = {kNone};
      }
    }
    at_ = p.sink;
    if (isDirect(node(p.sink))) return fillDirect(p);
    match(node(p.sink), Overloaded{[&](const HashBuild& build) UMB_INLINE { fill(p, build); },
                                   [&](const Collect&) UMB_INLINE {
                                     values_.clear();
                                     forEachColumn(p.sink, [&](const Column& c, ColumnInfo& info) { values_.push_back(encode(std::get<Computed>(c.value).value, info.encoding)); });
                                     const StateLayout::Rows& rows = result_.layout_[p.store];
                                     const ir::ValueId row = fn.newRow(rows.offset, rows.row.stride());
                                     size_t i = 0;
                                     forEachColumn(p.sink, [&](const Column&, ColumnInfo& info) { fn.store(row, rows.row.offsetOf(info.field), info.encoding.bytes, values_[i++]); });
                                   },
                                   [&](const GroupJoin& join) UMB_INLINE {
                                     const Pipe& filling = pipeOf(join.build);
                                     if (const NodeId before = foundBefore(p, join); before.index != kNone) return aggregate(p, nodes_[p.sink.index].entry = nodes_[before.index].entry);
                                     if (isDirect(node(join.build))) {
                                       const ir::ValueId present = findDirect(p.sink, filling, join.keys, false);
                                       fn.filter(std::span(&present, 1));
                                       return aggregate(p, nodes_[p.sink.index].entry);
                                     }
                                     const StateLayout::Table& table = result_.layout_[filling.hashed];
                                     const ir::ValueId key = keyOf(filling, join.keys, false);
                                     aggregate(p, nodes_[p.sink.index].entry = fn.lookup(table.offset, table.entry.stride(), key, table.keyBytes));
                                   },
                                   [&](const Aggregate& a) UMB_INLINE {
                                     if (!a.keys.count) aggregate(p, {ir::kFrame});
                                     else if (a.grouping == Grouping::Array) aggregate(p, findGroup(p, a));
                                     else aggregate(p, upsertGroup(p, a));
                                   },
                                   [](const auto&) UMB_INLINE {}});
  }

  /// The probe of this pipeline that has found the entries of the group join already, if there is one.
  NodeId foundBefore(const Pipe& p, const GroupJoin& join) const {
    const auto keys = items(plan_.exprLists, join.keys);
    for (NodeId id : chain(p))
      if (const auto* probe = std::get_if<HashProbe>(&node(id)); probe && probe->build == join.build && (probe->join == Join::Inner || probe->join == Join::Semi) && std::ranges::equal(items(plan_.exprLists, probe->keys), keys)) return id;
    return {kNone};
  }
  void translate(NodeId id, const HashProbe& probe) {
    const Pipe& filling = pipeOf(tableOf(probe.build));
    const bool keeps = probe.join != Join::Inner && probe.join != Join::Semi; // rows without an entry
    const auto* joined = std::get_if<GroupJoin>(&node(probe.build));
    const auto filterPresent = [&] {
      ir::ValueId& present = nodes_[id.index].present;
      if (joined) { // only these entries have a row
        const Pipe& from = pipeOf(probe.build);
        nodes_[id.index].presentField = states_[from.count].field;
        present = fn_->field(nodes_[id.index].entry, offsetOf(from, states_[from.count].field), sizeof(uint64_t), {0, std::min<uint64_t>(from.rowBound, INT64_MAX)});
      }
      if (keeps && probe.join != Join::Anti) return;
      const ir::ValueId fits = fn_->inRange(present, keeps ? ir::Range{0, 0} : ir::Range{1, UINT64_MAX});
      fn_->filter(std::span(&fits, 1));
    };
    if (isDirect(node(tableOf(probe.build)))) {
      findDirect(id, filling, probe.keys, keeps, !joined);
      return filterPresent();
    }
    const StateLayout::Table& table = result_.layout_[filling.hashed];
    const bool each = table.repeated == Repeated::Stays && (probe.join == Join::Inner || probe.join == Join::Outer);
    const ir::ValueId key = keyOf(filling, probe.keys, keeps);
    nodes_[id.index].entry = fn_->lookup(table.offset, table.entry.stride(), key, table.keyBytes, (each ? ir::kEach : 0) | (keeps ? ir::kOptional : 0), filling.rowsOut);
    nodes_[id.index].found = kNever;
    nodes_[id.index].present = {kNone};
    filtersText_ = false;
    if (joined) return filterPresent();
    if (probe.join != Join::Anti) return;
    const ir::ValueId none = fn_->compare(ir::Relation::Equal, linkOf(id), fn_->constant(ir::kNoLink));
    fn_->filter(std::span(&none, 1));
  }
  ir::ValueId linkOf(NodeId probe) { return fn_->field(nodes_[probe.index].entry, offsetof(EntryHeader, next), sizeof(uint64_t), {0, UINT64_MAX}); }
  /// Whether an optional probe has found an entry.
  ir::ValueId foundBy(NodeId probe) {
    ir::ValueId& found = nodes_[probe.index].found;
    if (found == kNever && nodes_[probe.index].present.index != kNone) found = bitOf(fn_->inRange(nodes_[probe.index].present, {1, UINT64_MAX}));
    if (found == kNever) found = bitOf(fn_->compare(ir::Relation::NotEqual, linkOf(probe), fn_->constant(ir::kNoLink)));
    return found;
  }

  /// The keys as the table has them. Rows with a null are dropped, or get a key that no entry has.
  ir::ValueId keyOf(const Pipe& filling, List<ExprId> list, bool keepsNulls) {
    const auto parts = keys(filling);
    const auto mine = items(plan_.exprLists, list);
    ir::ValueId valid = kNever;
    for (ExprId e : mine) valid = bothOf(valid, valueOf(e).valid);
    if (valid != kNever && !keepsNulls) {
      fn_->filter(std::span(&valid, 1));
      valid = kNever;
    }
    ir::ValueId key{kNone};
    for (size_t i = 0; i < mine.size(); ++i) {
      const Number n = valueOf(mine[i]);
      if (mine.size() == 1 && n.zeroIfNull && n.base == parts[0].lo) valid = kNever; // null is a zero already
      const ir::ValueId part = at(n, exprs_[mine[i].index], parts[i].lo);
      if (parts[i].width) fn_->assume(part, {0, parts[i].width - 1});
      key = i ? fn_->add(fn_->mul(key, fn_->constant(parts[i].width)), part) : part;
    }
    if (mine.size() > 1 && filling.noKey) key = fn_->add(key, fn_->constant(1));
    return masked(key, valid);
  }

  /// The distance of the value from `base`, or something very large if it is less.
  ir::ValueId distanceFrom(const Number& n, Int base) {
    const Int delta = n.base - base;
    const ir::Range r = fn_->range(n.ir);
    if (!delta) return n.ir;
    if (r.lo + delta < 0 || r.hi + delta >= kPowers) return fn_->wrap(ir::Op::Add, n.ir, fn_->constant(static_cast<uint64_t>(delta)));
    return delta > 0 ? fn_->add(n.ir, fn_->constant(static_cast<uint64_t>(delta))) : fn_->sub(n.ir, fn_->constant(static_cast<uint64_t>(-delta)));
  }
  /// The position of the entry with these keys in a direct table, and whether there is such a position for sure. Rows that
  /// cannot have an entry are dropped, or get a position behind the end.
  std::pair<ir::ValueId, bool> positionOf(const Pipe& filling, List<ExprId> list, bool keepsAll) {
    const auto parts = keys(filling);
    const auto mine = items(plan_.exprLists, list);
    predicates_.clear();
    const auto need = [&](ir::ValueId p) { if (p != kNever) predicates_.push_back(p); };
    for (ExprId e : mine) need(valueOf(e).valid);
    bool inside = !filling.isMeasured();
    values_.clear();
    for (size_t i = 0; i < mine.size(); ++i) {
      const KeyPart& part = parts[i];
      const Info& x = exprs_[mine[i].index];
      const ir::ValueId distance = distanceFrom(valueOf(mine[i]), part.lo);
      values_.push_back(distance);
      const uint64_t first = part.nulls; // nobody looks for the group with the null
      const bool fits = x.lo >= part.lo + first && x.hi <= part.hi;
      if (fits) continue;
      if (mine.size() > 1) {
        const ir::ValueId inTable = fn_->inRange(distance, {first, part.width - 1});
        need(inTable);
        if (keepsAll) values_.back() = masked(distance, inTable); // rows with other values stay, so nothing may be assumed about these
      } else if (inside = false; first && x.lo <= part.lo) {
        need(fn_->inRange(distance, {first, UINT64_MAX}));
      }
    }
    ir::ValueId valid = kNever;
    if (!keepsAll) fn_->filter(predicates_);
    else for (ir::ValueId p : predicates_) valid = bothOf(valid, p);
    // The distances have their ranges only because of the filter, which has to know those that they had before.
    ir::ValueId position = values_[0];
    uint64_t width = parts[0].width;
    for (size_t i = 1; i < mine.size(); ++i) {
      const ir::ValueId before = fn_->wrap(ir::Op::Mul, position, fn_->constant(parts[i].width), {0, (width - 1) * parts[i].width});
      width *= parts[i].width;
      position = fn_->wrap(ir::Op::Add, before, values_[i], {0, width - 1});
    }
    if (valid == kNever) return {position, inside};
    position = fn_->wrap(ir::Op::Add, position, fn_->constant(1));
    return {fn_->wrap(ir::Op::Add, masked(position, valid), fn_->constant(UINT64_MAX)), false}; // zero gets the largest number
  }
  /// Looks an entry up for the node. Returns the condition that there is one, if `reads` says that it is of interest.
  ir::ValueId findDirect(NodeId id, const Pipe& filling, List<ExprId> list, bool keepsAll, bool reads = true) {
    const StateLayout::Dense& table = result_.layout_[filling.direct];
    const auto [position, inside] = positionOf(filling, list, keepsAll);
    NodeInfo& info = nodes_[id.index];
    info.entry = fn_->at(table.offset, table.entry.stride(), position, (inside ? ir::kInside : 0) | (keepsAll && !inside ? ir::kOptional : 0));
    info.found = kNever;
    filtersText_ = false;
    if (!reads) return kNever;
    info.presentField = filling.present;
    info.present = fn_->field(info.entry, table.entry.offsetOf(filling.present), filling.presentBytes, {0, filling.presentLargest});
    return fn_->inRange(info.present, {1, UINT64_MAX});
  }
  void fillDirect(const Pipe& p) {
    const StateLayout::Dense& table = result_.layout_[p.direct];
    if (const auto* a = std::get_if<Aggregate>(&node(p.sink))) {
      const auto parts = keys(p);
      const auto mine = items(plan_.exprLists, a->keys);
      ir::ValueId position{kNone};
      for (size_t i = 0; i < mine.size(); ++i) {
        const ir::ValueId key = encode(mine[i], {parts[i].lo, sizeof(uint64_t), parts[i].nulls});
        fn_->assume(key, {0, parts[i].width - 1});
        position = i ? fn_->add(fn_->mul(position, fn_->constant(parts[i].width)), key) : key;
      }
      const int place = (p.isMeasured() ? 0 : ir::kInside) | (a->grouping == Grouping::Local ? ir::kOwn : 0);
      return aggregate(p, fn_->at(table.offset, table.entry.stride(), position, place));
    }
    const auto& build = std::get<HashBuild>(node(p.sink));
    const ir::ValueId position = positionOf(p, build.keys, false).first;
    const ir::ValueId entry = fn_->at(table.offset, table.entry.stride(), position, p.isMeasured() ? 0 : ir::kInside);
    const auto put = [&](const Handle& field, uint8_t bytes, ir::ValueId v) {
      // All rows with these keys bring the same values, so only the first one has to write.
      if (build.readFirst && build.duplicates == Duplicates::Drop) return fn_->storeNew(entry, table.entry.offsetOf(field), bytes, v);
      if (field != p.present || build.duplicates != Duplicates::Refuse) return fn_->store(entry, table.entry.offsetOf(field), bytes, v);
      if (!fn_->range(v).hi) v = fn_->constant(1); // no row gets here, such as with a join on 1 = 2
      fn_->assume(v, {1, UINT64_MAX});
      fn_->claim(entry, table.entry.offsetOf(field), bytes, v);
    };
    bool claimed = false;
    forEachColumn(p.sink, [&](const Column& c, ColumnInfo& info) {
      if (info.field == Handle{}) return; // the position says it
      claimed |= info.field == p.present;
      put(info.field, info.encoding.bytes, encode(std::get<Computed>(c.value).value, info.encoding));
    });
    if (!claimed) put(p.present, p.presentBytes, fn_->constant(1));
  }

  void fill(const Pipe& p, const HashBuild& build) {
    const StateLayout::Table& table = result_.layout_[p.hashed];
    const ir::ValueId key = keyOf(p, build.keys, false);
    const ir::ValueId entry = fn_->insert(table.offset, table.entry.stride(), table.keyBytes);
    fn_->store(entry, table.entry.offsetOf(p.key), table.keyBytes, key);
    forEachColumn(p.sink, [&](const Column& c, ColumnInfo& info) {
      if (info.field != p.key) fn_->store(entry, table.entry.offsetOf(info.field), info.encoding.bytes, encode(std::get<Computed>(c.value).value, info.encoding));
    });
  }

  ir::ValueId findGroup(const Pipe& p, const Aggregate& a) {
    const StateLayout::Groups& groups = result_.layout_[p.array];
    const auto parts = keys(p);
    ir::ValueId index{kNone};
    uint64_t first = 0; // the index of the first group
    for (size_t i = 0; i < parts.size(); ++i) {
      const ExprId e = items(plan_.exprLists, a.keys)[i];
      const Number n = valueOf(e);
      // Its distance from the smallest value is part of the address and does not have to be computed.
      const Int distance = parts[i].lo - n.base;
      ir::ValueId key = n.ir;
      if (exprs_[e.index].nullable ? !(n.zeroIfNull && distance == 0) : distance < 0) key = encode(e, {parts[i].lo, sizeof(uint64_t), exprs_[e.index].nullable});
      const uint64_t smallest = key == n.ir ? static_cast<uint64_t>(distance) : 0, largest = smallest + parts[i].width - 1;
      if (const ir::Range r = fn_->range(key); r.hi < smallest || r.lo > largest) key = fn_->constant(smallest); // no row comes here
      fn_->assume(key, {smallest, largest});
      index = i ? fn_->add(fn_->mul(index, fn_->constant(parts[i].width)), key) : key;
      first = first * parts[i].width + smallest;
    }
    return fn_->element(index, groups.offset, groups.group.stride(), groups.count, first);
  }

  ir::ValueId upsertGroup(const Pipe& p, const Aggregate& a) {
    const StateLayout::Rows& rows = result_.layout_[p.store];
    const auto parts = keys(p);
    const auto mine = items(plan_.exprLists, a.keys);
    std::array<ir::ValueId, 4> words;
    uint32_t count = 0;
    for (size_t i = 0; i < parts.size(); ++i) {
      const ir::ValueId key = encode(mine[i], {parts[i].lo, sizeof(uint64_t), exprs_[mine[i].index].nullable});
      if (parts[i].word == count) {
        words[count++] = key;
        continue;
      }
      fn_->assume(key, {0, parts[i].width - 1});
      ir::ValueId& word = words[parts[i].word];
      word = fn_->add(fn_->mul(word, fn_->constant(parts[i].width)), key);
    }
    // All values have to be there before, because what is only for new groups has to follow at once.
    values_.clear();
    const auto forEachCopy = [&](auto&& f) { // of a value that is the same in the whole group
      forEachColumn(p.sink, [&](const Column& c, ColumnInfo& info) {
        const auto* key = std::get_if<GroupKey>(&c.value);
        if (key && parts[key->index].width) f(mine[key->index], info.encoding, info.field);
      });
      for (const State_& s : states(p))
        if (s.kind == Kind::Any) f(s.argument, encodingOf(exprs_[s.argument.index]), s.field);
    };
    forEachCopy([&](ExprId e, const Encoding& encoding, const Handle&) { values_.push_back(encode(e, encoding)); });
    const ir::ValueId row = fn_->upsert(rows.offset, rows.row.stride(), std::span(words).first(count), a.grouping == Grouping::Partitioned);
    size_t i = 0;
    forEachCopy([&](ExprId, const Encoding& encoding, const Handle& field) {
      // More would not fit the registers, and writing them again does no harm.
      if (i < kMaxInits) fn_->init(row, rows.row.offsetOf(field), encoding.bytes, values_[i]);
      else fn_->store(row, rows.row.offsetOf(field), encoding.bytes, values_[i]);
      ++i;
    });
    return row;
  }

  void aggregate(const Pipe& p, ir::ValueId entry) {
    ir::ValueId own = kNever;
    const auto* const join = std::get_if<GroupJoin>(&node(p.sink));
    const bool readFirst = join ? join->readFirst : std::get<Aggregate>(node(p.sink)).readFirst;
    for (const State_& s : states(p)) {
      if (s.own && own == kNever) own = fn_->own(entry);
      const ir::ValueId target = s.own ? own : entry;
      if (s.kind == Kind::Any) { // new rows have it already
        if (isDirect(node(p.sink))) fn_->store(target, offsetOf(p, s.field), s.bytes, encode(s.argument, encodingOf(exprs_[s.argument.index])));
        continue;
      }
      const uint32_t offset = offsetOf(p, s.field);
      if (s.kind == Kind::Rows) {
        fn_->count(target, offset);
        continue;
      }
      const Number n = valueOf(s.argument);
      const Info& x = exprs_[s.argument.index];
      switch (s.kind) {
      case Kind::Values: fn_->sum(target, offset, n.valid == kNever ? fn_->constant(1) : bitOf(n.valid)); break;
      case Kind::Max: fn_->extreme(ir::Op::Max, target, offset, sizeof(uint64_t), encode(s.argument, {x.lo - 1, sizeof(uint64_t), true}), readFirst); break;
      case Kind::Min: { // the largest distance from above
        const Int above = x.hi + 1 - n.base;
        const ir::Range r = fn_->range(n.ir);
        const ir::ValueId from = fn_->constant(static_cast<uint64_t>(above));
        const ir::ValueId distance = above >= Int{r.hi} && above < kPowers ? fn_->sub(from, n.ir) : fn_->wrap(ir::Op::Sub, from, n.ir, {1, static_cast<uint64_t>(x.hi - x.lo + 1)});
        fn_->extreme(ir::Op::Max, target, offset, sizeof(uint64_t), masked(distance, n.valid), readFirst);
        break;
      }
      default:
        switch (s.form) {
        case Form::Plain: fn_->sum(target, offset, encode(s.argument, {0, sizeof(uint64_t), true})); break;
        case Form::Real: fn_->sumFloat(target, offset, masked(withSign(n), n.valid)); break;
        case Form::Wrapping: fn_->sumWrapping(target, offset, masked(withSign(n), n.valid)); break;
        case Form::Wide: fn_->sumWide(target, offset, masked(withSign(n), n.valid)); break;
        }
      }
    }
  }

  // ---- Conditions ---------------------------------------------------------------------------------

  ir::ValueId bitOf(ir::ValueId predicate) { return fn_->bit(predicate); }
  ir::ValueId opposite(ir::ValueId predicate) {
    const ir::ValueId bit = bitOf(predicate);
    return fn_->inRange(bit, {0, 0});
  }
  /// Both hold. What is never null stands for a condition that always holds.
  ir::ValueId bothOf(ir::ValueId a, ir::ValueId b) {
    if (a == kNever || a == b) return b;
    if (b == kNever) return a;
    const ir::Inst x = (*fn_)[a], y = (*fn_)[b];
    if (x.op == ir::Op::InRange && y.op == ir::Op::InRange && x.a == y.a) {
      const ir::Range m = fn_->interval(x), n = fn_->interval(y);
      return fn_->inRange({x.a}, {std::max(m.lo, n.lo), std::min(m.hi, n.hi)});
    }
    return fn_->both(bitOf(a), bitOf(b));
  }

  /// Adds what has to hold so that the condition is true, or false.
  void addPredicate(ExprId id, bool wanted) {
    const Expr& e = plan_.exprs[id.index];
    if (const auto* u = std::get_if<Unary>(&e); u && u->op == UnaryOp::Not) return addPredicate(u->a, !wanted);
    if (const auto* r = std::get_if<ColumnRef>(&e))
      if (const auto projected = projectedBy(r->column)) return addPredicate(*projected, wanted);
    if (const auto* t = std::get_if<TextTest>(&e); t && filtersText_) {
      fn_->filter(textFilter(*t, wanted));
      if (const ir::ValueId valid = valueOf(t->column).valid; valid != kNever) predicates_.push_back(valid);
      return;
    }
    if (const auto* b = std::get_if<Binary>(&e)) {
      if (b->op == (wanted ? BinaryOp::And : BinaryOp::Or)) return addPredicate(b->a, wanted), addPredicate(b->b, wanted);
      if (b->op < BinaryOp::And && (wanted || exprs_[b->a.index].type.kind != Type::Kind::String)) {
        for (ir::ValueId p : compare(*b, wanted))
          if (p != kNever) predicates_.push_back(p);
        return;
      }
    }
    predicates_.push_back(holds(id, wanted));
  }
  /// The expression behind a column of a Project.
  std::optional<ExprId> projectedBy(ColumnId id) const {
    const Column& c = plan_.columns[id.index];
    const auto* computed = std::get_if<Computed>(&c.value);
    if (computed && std::holds_alternative<Project>(node(c.node))) return computed->value;
    return {};
  }
  TextFilter textFilter(const TextTest& t, bool wanted) const {
    const TextPattern& pattern = plan_.patterns[t.pattern];
    return {.column = std::get<TableColumn>(plan_.columns[t.column.index].value).index, .wanted = wanted, .pattern = pattern.pattern, .test = pattern.test};
  }

  /// Whether the condition is true, or whether it is false. It is neither if it is null.
  ir::ValueId holds(ExprId id, bool wanted) {
    Info& info = exprs_[id.index];
    if (std::exchange(info.heldIn[wanted], pass_) == pass_) return info.holds[wanted];
    const auto ofValue = [&] {
      const Number n = valueOf(id);
      return bothOf(compareWith(ir::Relation::Equal, n.ir, Int{wanted} - n.base), n.valid);
    };
    const ir::ValueId result = match(plan_.exprs[id.index], Overloaded{
        [&](const Binary& b) UMB_INLINE {
          if (b.op >= BinaryOp::And) {
            const ir::ValueId x = holds(b.a, wanted), y = holds(b.b, wanted);
            return (b.op == BinaryOp::And) == wanted ? bothOf(x, y) : fn_->either(bitOf(x), bitOf(y));
          }
          const auto parts = compare(b, wanted);
          if (exprs_[b.a.index].type.kind == Type::Kind::String && !wanted) return fn_->either(bitOf(parts[0]), bitOf(parts[1]));
          return bothOf(bothOf(parts[0], parts[1]), parts[2]);
        },
        [&](const Unary& u) UMB_INLINE {
          if (u.op == UnaryOp::Not) return holds(u.a, !wanted);
          const ir::ValueId valid = valueOf(u.a).valid; // IsNull; no other one is a condition
          if (valid == kNever) return fn_->constant(!wanted);
          return wanted ? opposite(valid) : valid;
        },
        [&](const ColumnRef& r) UMB_INLINE {
          if (const auto projected = projectedBy(r.column)) return holds(*projected, wanted);
          return ofValue();
        },
        [&](const TextTest& t) UMB_INLINE {
          if (!wanted) {
            const ir::ValueId valid = valueOf(t.column).valid;
            return bothOf(opposite(passes(id, t)), valid);
          }
          return bothOf(passes(id, t), valueOf(t.column).valid);
        },
        [&](const auto&) UMB_INLINE { return ofValue(); }});
    return info.holds[wanted] = result;
  }
  /// The outcome of the test as the runtime writes it down for all rows.
  ir::ValueId passes(ExprId id, const TextTest& t) {
    Info& info = exprs_[id.index];
    if (std::exchange(info.testedIn, pass_) != pass_) info.test = fn_->derive(textFilter(t, true), derived_++);
    return info.test;
  }

  /// Up to three predicates. All have to hold so that the comparison is true, or false. One of them has to hold if a
  /// string shall not be equal.
  std::array<ir::ValueId, 3> compare(const Binary& b, bool wanted) {
    using ir::Relation;
    if (exprs_[b.a.index].type.kind == Type::Kind::String) {
      const auto& words = std::get<Constant>(plan_.exprs[b.b.index]).raw;
      const uint32_t column = tableColumn(b.a);
      std::array<ir::ValueId, 3> parts{kNever, kNever, kNever};
      for (uint32_t i = 0; i < words.size(); ++i) {
        const ir::ValueId word = fn_->load(column, sizeof(ShortString), {0, UINT64_MAX}, i * sizeof(uint64_t));
        parts[i] = compareWith(wanted ? Relation::Equal : Relation::NotEqual, word, words[i]);
      }
      return parts;
    }
    Number x = valueOf(b.a), y = valueOf(b.b);
    if (exprs_[b.a.index].type.kind == Type::Kind::Double) {
      const bool equal = b.op == BinaryOp::Equal || b.op == BinaryOp::NotEqual;
      const ir::ValueId bit = fn_->floating(equal ? ir::FloatOp::Equal : b.op == BinaryOp::Less ? ir::FloatOp::Less : ir::FloatOp::LessEqual, withSign(x), withSign(y));
      return {wanted == (b.op != BinaryOp::NotEqual) ? bit : opposite(bit), x.valid, y.valid};
    }
    Relation relation = b.op == BinaryOp::Less ? Relation::Less : b.op == BinaryOp::LessEqual ? Relation::LessEqual : b.op == BinaryOp::Equal ? Relation::Equal : Relation::NotEqual;
    ExprId left = b.a, right = b.b;
    if (!wanted) {
      switch (relation) {
      case Relation::Less: relation = Relation::LessEqual, std::swap(x, y), std::swap(left, right); break;
      case Relation::LessEqual: relation = Relation::Less, std::swap(x, y), std::swap(left, right); break;
      case Relation::Equal: relation = Relation::NotEqual; break;
      case Relation::NotEqual: relation = Relation::Equal; break;
      }
    }
    const auto result = [&](ir::ValueId p) -> std::array<ir::ValueId, 3> { return {p, x.valid, y.valid}; };
    if (const ir::Range r = fn_->range(y.ir); r.isPoint()) return result(compareWith(relation, x.ir, y.base + r.lo - x.base));
    if (const ir::Range r = fn_->range(x.ir); r.isPoint()) {
      const Int k = x.base + r.lo - y.base;
      if (relation == Relation::Less) return result(atLeast(y.ir, k + 1));
      if (relation == Relation::LessEqual) return result(atLeast(y.ir, k));
      return result(compareWith(relation, y.ir, k));
    }
    // The same distance on both sides, which is the smaller one, so that nothing gets negative.
    const Int base = std::min(x.base, y.base);
    return result(fn_->compare(relation, at(x, exprs_[left.index], base), at(y, exprs_[right.index], base)));
  }
  ir::ValueId atLeast(ir::ValueId v, Int k) {
    if (k >= kPowers) return fn_->constant(0);
    return fn_->inRange(v, {static_cast<uint64_t>(std::max<Int>(k, 0)), UINT64_MAX});
  }
  ir::ValueId compareWith(ir::Relation relation, ir::ValueId v, Int k) {
    switch (relation) {
    case ir::Relation::Less: --k; [[fallthrough]];
    case ir::Relation::LessEqual:
      if (k < 0) return fn_->constant(0);
      return fn_->inRange(v, {0, static_cast<uint64_t>(std::min<Int>(k, UINT64_MAX))});
    default:
      if (k < 0 || k >= kPowers) return fn_->constant(relation == ir::Relation::NotEqual);
      return fn_->compare(relation, v, fn_->constant(static_cast<uint64_t>(k)));
    }
  }
  /// Strings are only in tables.
  uint32_t tableColumn(ExprId id) const {
    return std::get<TableColumn>(plan_.columns[std::get<ColumnRef>(plan_.exprs[id.index]).column.index].value).index;
  }

  // ---- Values -------------------------------------------------------------------------------------

  static ir::Range rangeOf(const Info& info, Int base) {
    return {static_cast<uint64_t>(std::max<Int>(info.lo - base, 0)), static_cast<uint64_t>(std::min<Int>(info.hi - base, UINT64_MAX))};
  }
  /// The distance of the value from `base`, which must not be larger than the value. Anything if the value is null.
  ir::ValueId at(const Number& n, const Info& info, Int base) {
    const Int delta = n.base - base;
    if (!delta) return n.ir;
    const ir::Range r = fn_->range(n.ir);
    if (r.lo + delta >= 0 && r.hi + delta < kPowers)
      return delta > 0 ? fn_->add(n.ir, fn_->constant(static_cast<uint64_t>(delta))) : fn_->sub(n.ir, fn_->constant(static_cast<uint64_t>(-delta)));
    return fn_->wrap(ir::Op::Add, n.ir, fn_->constant(static_cast<uint64_t>(delta)), rangeOf(info, base));
  }
  /// The value as 64 bits with a sign, or the bits of a double.
  ir::ValueId withSign(const Number& n) {
    if (!n.base) return n.ir;
    if (fn_->range(n.ir).isPoint()) return fn_->constant(fn_->range(n.ir).lo + static_cast<uint64_t>(n.base));
    return fn_->wrap(ir::Op::Add, n.ir, fn_->constant(static_cast<uint64_t>(n.base)));
  }
  /// Zero instead of a null.
  ir::ValueId masked(ir::ValueId v, ir::ValueId valid) {
    if (valid == kNever) return v;
    const ir::Range bit = fn_->range(valid);
    if (bit.isPoint()) return bit.lo ? v : fn_->constant(0);
    return fn_->range(v) == ir::Range{1, 1} ? bitOf(valid) : fn_->mul(v, bitOf(valid));
  }
  /// The value as it lies in memory.
  ir::ValueId encode(ExprId id, const Encoding& e) {
    const Number n = valueOf(id);
    const Info& info = exprs_[id.index];
    const ir::ValueId v = n.valid != kNever && n.zeroIfNull && n.base == e.base ? n.ir : masked(at(n, info, e.base), n.valid);
    const uint64_t largest = rangeOf(info, e.base).hi;
    if (fn_->range(v).lo > largest) return fn_->constant(largest); // no row gets here, such as with a join on 1 = 2
    if (fn_->range(v).hi > largest) fn_->assume(v, {0, largest});
    return v;
  }

  /// What lies in memory. `fetch` reads bytes at an offset.
  template <class Fetch>
  Number decode(const Info& info, const Encoding& e, bool mayBeMissing, Fetch&& fetch) {
    Number n{.base = e.base};
    ir::Range r = rangeOf(info, e.base);
    const bool nullable = e.nullable && (info.nullable || mayBeMissing);
    if (r.isPoint() && !nullable) {
      n.ir = fn_->constant(r.lo);
      return n;
    }
    if (nullable || mayBeMissing) r.lo = 0;
    n.ir = fetch(r);
    n.zeroIfNull = nullable || mayBeMissing;
    if (nullable) n.valid = fn_->inRange(n.ir, {1, UINT64_MAX});
    return n;
  }

  /// Computes each value when it is needed first. Nothing in a pipeline jumps over what follows other than to the next
  /// row or match, so it is there from then on.
  const Number& valueOf(ExprId id) {
    Info& info = exprs_[id.index];
    if (info.madeIn != pass_) {
      info.number = make(id, info);
      info.madeIn = pass_;
    }
    return info.number;
  }
  Number make(ExprId id, const Info& info) {
    return match(plan_.exprs[id.index], Overloaded{
        [&](const Constant& c) UMB_INLINE -> Number {
          if (c.null) return {.ir = fn_->constant(0), .valid = fn_->constant(0), .zeroIfNull = true};
          const auto v = static_cast<int64_t>(c.raw[0]);
          if (v < 0 && c.type.kind != Type::Kind::Double) return {.ir = fn_->constant(0), .base = v};
          return {.ir = fn_->constant(c.raw[0])};
        },
        [&](const ColumnRef& r) UMB_INLINE -> Number { return valueOf(r.column); },
        [&](const Binary& b) UMB_INLINE -> Number {
          if (b.op >= BinaryOp::Less) return condition(id, info);
          const Number x = valueOf(b.a), y = valueOf(b.b);
          if (info.type.kind == Type::Kind::Double) return compute(b.op, x, y, exprs_[b.b.index].reals.canBeZero());
          return compute(b.op, x, exprs_[b.a.index], y, exprs_[b.b.index], info);
        },
        [&](const Unary& u) UMB_INLINE -> Number {
          const Info& x = exprs_[u.a.index];
          switch (u.op) {
          case UnaryOp::Not:
          case UnaryOp::IsNull: return condition(id, info);
          case UnaryOp::ToDouble: {
            const Number n = valueOf(u.a);
            return {.ir = toDouble(withSign(n), x.type.scale), .valid = n.valid};
          }
          case UnaryOp::Days: return valueOf(u.a);
          case UnaryOp::Floor:
          case UnaryOp::Ceiling:
          case UnaryOp::Round: {
            const Number n = valueOf(u.a);
            ir::ValueId v = masked(withSign(n), n.valid); // null must not end the query
            if (u.amount) v = fn_->floating(ir::FloatOp::Mul, v, real(static_cast<double>(powerOfTen(u.amount))));
            const ir::ValueId whole = fn_->floating(u.op == UnaryOp::Floor ? ir::FloatOp::Floor : u.op == UnaryOp::Ceiling ? ir::FloatOp::Ceiling : ir::FloatOp::Nearest, v, v);
            if (!wholesOf(u.op, x.reals, u.amount)) return withChecks(whole, info, n.valid);
            return {.ir = fn_->wrap(ir::Op::Add, whole, fn_->constant(static_cast<uint64_t>(-info.lo)), rangeOf(info, info.lo)), .valid = n.valid, .base = info.lo};
          }
          case UnaryOp::Rescale: {
            if (!u.amount) return valueOf(u.a);
            Info factor;
            factor.lo = factor.hi = powerOfTen(u.amount);
            return compute(BinaryOp::Mul, valueOf(u.a), x, {.ir = fn_->constant(static_cast<uint64_t>(factor.lo))}, factor, info);
          }
          case UnaryOp::Year: {
            Number n = throughMap(valueOf(u.a), x, [&](Int day, std::span<uint8_t> years) { // a year at a time
              size_t done = 0;
              for (Int year = info.lo; done < years.size(); ++year) {
                const Int next = year < info.hi ? firstDayOf(static_cast<int64_t>(year + 1)) - day : static_cast<Int>(years.size());
                const auto end = static_cast<size_t>(std::clamp(next, static_cast<Int>(done), static_cast<Int>(years.size())));
                std::memset(years.data() + done, static_cast<int>(year - info.lo), end - done);
                done = end;
              }
            });
            n.base = info.lo;
            return n;
          }
          }
          std::unreachable();
        },
        [&](const Case& c) UMB_INLINE { return choose(c, info); },
        [&](const Mapped& m) UMB_INLINE {
          const auto bytes = items(plan_.bytes, m.bytes);
          Number n = throughMap(valueOf(m.value), exprs_[m.value.index], [&](Int value, std::span<uint8_t> results) {
            for (uint8_t& r : results) {
              const Int i = value++ - m.first;
              r = i >= 0 && i < static_cast<Int>(bytes.size()) ? static_cast<uint8_t>(bytes[static_cast<size_t>(i)] + info.split) : uint8_t{0};
            }
          });
          if (info.split) {
            n.base = -1;
            n.valid = normal(bothOf(fn_->inRange(n.ir, {1, UINT64_MAX}), n.valid));
          }
          return n;
        },
        [&](const Translated& t) UMB_INLINE {
          const Translation& by = *t.by;
          const Number& x = valueOf(t.value);
          Number n{.ir = x.ir, .valid = x.valid, .base = by.base};
          Int first = by.first - 1, base = x.base; // null is before the first value
          if (const ir::Range r = fn_->range(n.ir); base + r.lo < first || base + r.hi - first >= static_cast<Int>(by.numbers.size()))
            base = exprs_[t.value.index].lo - 1, n.ir = within(x, exprs_[t.value.index]);
          n.ir = fn_->map(n.ir, by.numbers.subspan(static_cast<size_t>(base + fn_->range(n.ir).lo - first)), {0, by.largest});
          return n;
        },
        [&](const TextTest&) UMB_INLINE { return condition(id, info); },
        [&](const Scalar& s) UMB_INLINE { return valueOfScalar(s); },
        [&](const Parameter&) UMB_INLINE {
          const auto bound = std::ranges::find(result_.bounds_, id.index, &CompiledPlan::Bound::expression);
          Number n = decode(info, encodingOf(info), false, [&](ir::Range r) { return fn_->param(result_.layout_.offsetOf(bound->slot), r); });
          n.valid = normal(n.valid);
          return n;
        }});
  }

  /// A predicate that always holds is none.
  ir::ValueId normal(ir::ValueId valid) const { return valid != kNever && fn_->range(valid) == ir::Range{1, 1} ? kNever : valid; }

  /// A condition as a value.
  Number condition(ExprId id, const Info& info) {
    const ir::ValueId isTrue = bitOf(holds(id, true));
    Number n{.ir = isTrue, .zeroIfNull = true};
    if (info.nullable) n.valid = normal(fn_->either(isTrue, bitOf(holds(id, false))));
    return n;
  }

  ir::ValueId toDouble(ir::ValueId withSign, uint32_t scale) {
    const ir::ValueId v = fn_->floating(ir::FloatOp::FromInt, withSign, withSign);
    return scale ? fn_->floating(ir::FloatOp::Div, v, real(static_cast<double>(powerOfTen(scale)))) : v;
  }
  ir::ValueId real(double v) { return fn_->constant(std::bit_cast<uint64_t>(v)); }

  Number compute(BinaryOp op, const Number& x, const Number& y, bool canBeZero) {
    Number n{.valid = bothOf(x.valid, y.valid)};
    const ir::ValueId a = withSign(x), b = withSign(y);
    if (op == BinaryOp::Div && canBeZero) n.valid = normal(bothOf(n.valid, opposite(fn_->floating(ir::FloatOp::Equal, b, real(0)))));
    n.ir = fn_->floating(op == BinaryOp::Add ? ir::FloatOp::Add : op == BinaryOp::Sub ? ir::FloatOp::Sub : op == BinaryOp::Mul ? ir::FloatOp::Mul : ir::FloatOp::Div, a, b);
    return n;
  }

  /// Integers. `result` has the range, cut to what 64 bits can hold.
  Number compute(BinaryOp op, const Number& x, const Info& ofX, const Number& y, const Info& ofY, const Info& result) {
    Number n{.valid = bothOf(x.valid, y.valid)};
    if (ofX.hi - ofX.lo >= kPowers || result.overflows) {
      // Nulls could be anything, and must not end the query.
      const ir::ValueId a = masked(withSign(x), x.valid), b = masked(withSign(y), y.valid);
      return withChecks(fn_->checked(op == BinaryOp::Add ? ir::Op::AddChecked : op == BinaryOp::Sub ? ir::Op::SubChecked : ir::Op::MulChecked, a, b), result, n.valid);
    }
    const ir::Range r = fn_->range(x.ir), s = fn_->range(y.ir);
    if (op == BinaryOp::Add) {
      if (Int{r.hi} + s.hi < kPowers) {
        n.ir = isZero(s) ? x.ir : isZero(r) ? y.ir : fn_->add(x.ir, y.ir);
        n.base = x.base + y.base;
        return n;
      }
    } else if (op == BinaryOp::Sub) {
      const Int missing = std::max<Int>(Int{s.hi} - r.lo, 0); // so that the difference cannot be negative
      if (r.hi + missing < kPowers) {
        const ir::ValueId from = missing ? fn_->add(x.ir, fn_->constant(static_cast<uint64_t>(missing))) : x.ir;
        n.ir = isZero(s) ? from : fn_->sub(from, y.ir);
        n.base = x.base - y.base - missing;
        return n;
      }
    } else {
      if (r.isPoint()) return times(y, x.base + r.lo, n);
      if (s.isPoint()) return times(x, y.base + s.lo, n);
      if (ofX.lo >= 0 && ofY.lo >= 0 && (!x.base || x.valid == kNever) && (!y.base || y.valid == kNever)) {
        const ir::ValueId a = at(x, ofX, 0), b = at(y, ofY, 0);
        if (multiply(fn_->range(a).hi, fn_->range(b).hi) < kPowers) {
          n.ir = fn_->mul(a, b);
          return n;
        }
      }
    }
    // The steps in between do not fit, but the result does.
    const ir::ValueId a = withSign(x), b = withSign(y);
    const ir::Op plain = op == BinaryOp::Add ? ir::Op::Add : op == BinaryOp::Sub ? ir::Op::Sub : ir::Op::Mul;
    const ir::ValueId v = fn_->range(a).isPoint() && op != BinaryOp::Sub ? fn_->wrap(plain, b, a) : fn_->wrap(plain, a, b);
    n.base = result.lo;
    const ir::ValueId distance = result.lo ? fn_->wrap(ir::Op::Add, v, fn_->constant(static_cast<uint64_t>(-result.lo)), rangeOf(result, result.lo)) : v;
    if (!result.lo) fn_->assume(distance, rangeOf(result, 0));
    n.ir = masked(distance, n.valid);
    n.zeroIfNull = n.valid != kNever;
    return n;
  }
  static bool isZero(ir::Range r) { return r == ir::Range{0, 0}; }
  /// Whether the result is in the range of 64 bits with a sign, for all values that these can have.
  /// n = x * factor, if the steps fit.
  Number times(const Number& x, Int factor, Number n) {
    const ir::Range r = fn_->range(x.ir);
    const Int size = factor < 0 ? -factor : factor;
    if (!factor) {
      n.ir = fn_->constant(0);
      return n;
    }
    if (multiply(r.hi, size) >= kPowers) { // only if the distance is large, so there is one from which it is not
      const ir::ValueId v = fn_->wrap(ir::Op::Mul, x.ir, fn_->constant(static_cast<uint64_t>(factor)));
      const Int a = multiply(x.base + r.lo, factor), b = multiply(x.base + r.hi, factor);
      n.base = std::min(a, b);
      n.ir = fn_->wrap(ir::Op::Add, v, fn_->constant(static_cast<uint64_t>(multiply(x.base, factor) - n.base)), {0, static_cast<uint64_t>(std::max(a, b) - n.base)});
      return n;
    }
    const ir::ValueId amount = fn_->constant(static_cast<uint64_t>(size));
    if (factor > 0) {
      n.ir = size == 1 ? x.ir : fn_->mul(x.ir, amount);
      n.base = x.base * factor;
      n.zeroIfNull = x.zeroIfNull && n.valid == x.valid;
    } else { // from the largest one down
      n.ir = fn_->sub(fn_->constant(r.hi), x.ir);
      if (size != 1) n.ir = fn_->mul(n.ir, amount);
      n.base = (x.base + r.hi) * factor;
    }
    return n;
  }
  /// The result of a checked instruction. The smallest number ends the query as well, because there has to be one more
  /// value that stands for null.
  Number withChecks(ir::ValueId v, const Info& result, ir::ValueId valid) {
    const ir::ValueId below = fn_->checked(ir::Op::SubChecked, v, fn_->constant(1));
    return {.ir = fn_->wrap(ir::Op::Add, below, fn_->constant(uint64_t{1} << 63), rangeOf(result, kSmallest)), .valid = valid, .base = kSmallest};
  }

  /// The value minus (info.lo - 1), which is zero for null, and no more than it can be.
  ir::ValueId within(const Number& x, const Info& info) {
    const Int base = info.lo - 1;
    const ir::ValueId v = masked(at(x, info, base), x.valid);
    const ir::Range known = rangeOf(info, base);
    if (fn_->range(v).hi > known.hi) fn_->assume(v, {0, known.hi});
    return v;
  }

  /// Looks the value up in a table. f(first, results) fills in the results for consecutive values, each as the distance from
  /// zero. Some of these can be out of the range that `info` has.
  template <class F>
  Number throughMap(const Number& x, const Info& info, F&& f) {
    Number n{.valid = x.valid};
    ir::ValueId v = x.ir;
    Int base = x.base;
    if (const ir::Range r = fn_->range(v); Int{r.hi} - r.lo > info.hi - info.lo + 1) { // far more than there are values
      base = info.lo - 1;
      v = within(x, info);
    }
    const ir::Range r = fn_->range(v);
    bytes_.resize(r.hi - r.lo + 1);
    f(base + r.lo, std::span(bytes_));
    n.ir = fn_->map(v, bytes_);
    return n;
  }

  /// Only one of the two sides is not multiplied by zero.
  Number choose(const Case& c, const Info& info) {
    const Encoding e = encodingOf(info);
    const ir::ValueId condition = bitOf(holds(c.condition, true));
    const auto sideOf = [&](ExprId id) { // an untyped null has no range
      const Number n = valueOf(id);
      return n.valid != kNever && fn_->range(n.valid) == ir::Range{0, 0} ? fn_->constant(0) : encode(id, e);
    };
    Number n{.base = e.base};
    if (const ir::Range r = fn_->range(condition); r.isPoint()) {
      n.ir = sideOf(r.lo ? c.then : c.otherwise);
    } else {
      const ir::ValueId then = sideOf(c.then), otherwise = sideOf(c.otherwise);
      const auto times = [&](ir::ValueId v, ir::ValueId bit) { return isZero(fn_->range(v)) ? v : masked(v, bit); };
      const ir::ValueId x = times(then, condition), y = isZero(fn_->range(otherwise)) ? otherwise : times(otherwise, bitOf(opposite(condition)));
      const ir::Range ofX = fn_->range(x), ofY = fn_->range(y);
      n.ir = isZero(ofY) ? x : isZero(ofX) ? y : fn_->wrap(ir::Op::Add, x, y, {0, std::max(ofX.hi, ofY.hi)});
    }
    if (e.nullable) n.valid = normal(fn_->inRange(n.ir, {1, UINT64_MAX})), n.zeroIfNull = true;
    return n;
  }

  const Number& valueOf(ColumnId id) {
    ColumnInfo& info = columns_[id.index];
    if (info.madeIn != pass_) {
      info.number = make(plan_.columns[id.index], info);
      info.madeIn = pass_;
    }
    return info.number;
  }
  Number make(const Column& column, const ColumnInfo& info) {
    const auto field = [&](const Pipe& from, const Handle& handle, uint32_t more, uint8_t bytes, ir::Range r) {
      const NodeInfo& at = nodes_[column.node.index];
      if (at.present.index != kNone && !more && handle == at.presentField) return at.present;
      return fn_->field(at.entry, offsetOf(from, handle) + more, bytes, r);
    };
    const auto inEntry = [&](const Pipe& from, const ColumnInfo& kept, bool optional) {
      Number n = decode(kept, kept.encoding, optional, [&](ir::Range r) { return field(from, kept.field, 0, kept.encoding.bytes, r); });
      n.valid = normal(n.valid);
      return n;
    };
    return match(column.value, Overloaded{
        [&](const TableColumn& c) UMB_INLINE -> Number {
          const TableSchema& table = *tables_[std::get<Scan>(node(column.node)).table].schema;
          const ColumnSchema& schema = table.columns[c.index];
          if (schema.type.kind == Type::Kind::Text) {
            Number n{.ir = fn_->rowId()};
            if (schema.nullable) n.valid = fn_->load(schema.validity, 1, {0, 1});
            return n;
          }
          Number n{.ir = fn_->load(c.index, schema.bytes, {schema.nullable ? 0 : schema.min, schema.max}), .base = schema.base};
          if (schema.nullable) n.valid = normal(fn_->inRange(n.ir, {1, UINT64_MAX})), n.zeroIfNull = true;
          return n;
        },
        [&](const Computed& c) UMB_INLINE -> Number {
          if (std::holds_alternative<Project>(node(column.node))) return valueOf(c.value);
          return inEntry(pipeOf(column.node), info, false);
        },
        [&](const FromEntry& c) UMB_INLINE {
          const auto* probe = std::get_if<HashProbe>(&node(column.node));
          const bool optional = probe && probe->join == Join::Outer;
          ColumnId id = c.kept;
          if (const auto* joined = std::get_if<FromEntry>(&plan_.columns[id.index].value)) id = joined->kept; // of a GroupJoin, whose entries these are
          const Pipe& from = pipeOf(plan_.columns[id.index].node);
          const ColumnInfo& kept = columns_[id.index];
          Number n;
          if (kept.key != kNone && (probe || at_ == column.node)) { // the row itself has it
            n = valueOf(items(plan_.exprLists, probe ? probe->keys : std::get<GroupJoin>(node(column.node)).keys)[kept.key]);
            n.valid = optional ? foundBy(column.node) : kNever, n.zeroIfNull = false;
            return n;
          }
          if (const auto* a = std::get_if<Aggregated>(&plan_.columns[id.index].value)) {
            n = ofAggregate(from, *a, kept, optional, [&](const Handle& h, uint32_t more, uint8_t bytes, ir::Range r) { return field(from, h, more, bytes, r); });
            if (optional) n.zeroIfNull |= a->function == Function::Count || a->function == Function::CountRows, n.valid = bothOf(n.valid, foundBy(column.node));
            return n;
          }
          n = inEntry(from, kept, optional);
          if (!optional) return n;
          const bool joined = std::holds_alternative<GroupJoin>(node(probe->build)); // then the entry may be there without a row
          if (!kept.encoding.nullable) n.valid = foundBy(column.node);
          else if (joined) n.valid = bothOf(n.valid, foundBy(column.node));
          if (joined) n.zeroIfNull = false;
          return n;
        },
        [&](const Found&) UMB_INLINE -> Number { return {.ir = foundBy(column.node)}; },
        [&](const GroupKey&) UMB_INLINE { return inEntry(pipeOf(column.node), info, false); },
        [&](const Aggregated& c) UMB_INLINE {
          const Pipe& from = pipeOf(column.node);
          const ir::ValueId row = nodes_[column.node.index].entry;
          return ofAggregate(from, c, info, false, [&](const Handle& field, uint32_t more, uint8_t bytes, ir::Range r) { return fn_->field(row, offsetOf(from, field) + more, bytes, r); });
        }});
  }

  Number valueOfScalar(const Scalar& s) {
    const ColumnInfo& info = columns_[s.column.index];
    const Column& column = plan_.columns[s.column.index];
    const Pipe& from = pipeOf(column.node);
    if (const auto* a = std::get_if<Aggregated>(&column.value))
      return ofAggregate(from, *a, info, false, [&](const Handle& field, uint32_t more, uint8_t, ir::Range r) { return fn_->param(offsetOf(from, field) + more, r); });
    Number n = decode(info, info.encoding, true, [&](ir::Range r) { return fn_->param(result_.layout_.offsetOf(from.single) + offsetOf(from, info.field), r); });
    n.valid = normal(n.valid);
    return n;
  }

  /// `fetch` reads a field of the finished aggregate.
  template <class Fetch>
  Number ofAggregate(const Pipe& p, const Aggregated& c, const ColumnInfo& info, bool mayBeMissing, Fetch&& fetch) {
    const auto count = [&](uint64_t largest) { return fetch(countOf(p, info).field, 0, 8, ir::Range{0, largest}); };
    if (c.function == Function::CountRows || c.function == Function::Count) return {.ir = count(static_cast<uint64_t>(info.hi))};
    const State_& s = states_[info.aggregate];
    const Info& x = exprs_[s.argument.index];
    const auto most = [&] { return static_cast<uint64_t>(x.hi - x.lo + 1); };
    Number n;
    switch (s.kind) {
    case Kind::Any: {
      const Encoding e = encodingOf(x);
      n = decode(x, e, mayBeMissing, [&](ir::Range r) { return fetch(s.field, 0, e.bytes, r); });
      n.valid = normal(n.valid);
      return n;
    }
    case Kind::Max:
    case Kind::Min:
      n.ir = fetch(s.field, 0, 8, ir::Range{info.nullable || mayBeMissing ? 0u : 1u, most()});
      if (info.nullable) n.valid = fn_->inRange(n.ir, {1, UINT64_MAX});
      n.base = x.lo - 1;
      n.zeroIfNull = true;
      if (s.kind == Kind::Min) n.ir = fn_->sub(fn_->constant(most()), n.ir), n.base = x.lo, n.zeroIfNull = false;
      return n;
    default: break;
    }
    if (info.count != kNone && info.nullable) n.valid = fn_->inRange(count(std::min<uint64_t>(p.rowBound, INT64_MAX)), {1, UINT64_MAX});
    const auto half = [&](uint32_t offset) { return fetch(s.field, offset, 8, ir::Range{0, UINT64_MAX}); };
    const auto sum = [&] { // with a sign
      const ir::ValueId low = half(0);
      return s.form != Form::Wide ? low : fn_->narrow(low, half(8));
    };
    if (c.function == Function::Average) {
      const ir::ValueId rows = count(std::min<uint64_t>(p.rowBound, INT64_MAX));
      const ir::ValueId low = half(0);
      const ir::ValueId total = s.form == Form::Real ? low : s.form == Form::Wide ? fn_->floating(ir::FloatOp::FromWide, low, half(8)) : fn_->floating(ir::FloatOp::FromInt, low, low);
      n.ir = fn_->floating(ir::FloatOp::Div, total, fn_->floating(ir::FloatOp::FromInt, rows, rows));
      if (s.form != Form::Real && x.type.scale) n.ir = fn_->floating(ir::FloatOp::Div, n.ir, real(static_cast<double>(powerOfTen(x.type.scale))));
      return n;
    }
    n.zeroIfNull = true; // nothing was added
    switch (s.form) {
    case Form::Plain: n.ir = fetch(s.field, 0, 8, ir::Range{0, static_cast<uint64_t>(info.hi)}); break;
    case Form::Real: n.ir = sum(); break;
    case Form::Wrapping:
      n.base = info.lo;
      n.ir = fn_->wrap(ir::Op::Add, sum(), fn_->constant(static_cast<uint64_t>(-info.lo)), rangeOf(info, info.lo));
      n.zeroIfNull = false;
      break;
    case Form::Wide: return withChecks(sum(), info, n.valid);
    }
    return n;
  }

  CompiledPlan& result_;
  const Plan& plan_;
  const std::span<const TableData> tables_;
  std::pmr::vector<NodeInfo> nodes_;
  std::pmr::vector<Info> exprs_;
  std::pmr::vector<ColumnInfo> columns_;
  uint32_t nodeCount_, exprCount_, columnCount_; // of these three
  std::pmr::vector<Pipe> pipes_;
  std::pmr::vector<NodeId> chain_;
  std::pmr::vector<State_> states_;
  std::pmr::vector<KeyPart> keys_;
  std::pmr::vector<ir::ValueId> predicates_;
  std::pmr::vector<ir::ValueId> values_;
  std::pmr::vector<uint8_t> bytes_;
  NodeId at_;
  NodeId source_;      // whose rows are the result
  uint32_t depth_ = 0; // of the recursion
  uint32_t pass_ = 0;  // one for each time that `check` or `translate` goes through a pipeline
  ir::Function* fn_ = nullptr;
  bool filtersText_ = false; // nothing has happened yet in the pipeline, so the runtime can still drop rows
  uint32_t derived_ = 0;     // position of the next column that the runtime makes
};

CompiledPlan::CompiledPlan(Compiler& compiler, const Plan& plan, std::span<const TableData> tables, Strategy strategy) {
  std::array<std::byte, 16384> buffer;
  std::pmr::monotonic_buffer_resource scratch(buffer.data(), buffer.size());
  Planner(*this, plan, tables, &scratch).compile(compiler, strategy);
}

std::span<const TableUse> CompiledPlan::usesOf(const Pipeline& p) const { return std::span(uses_).subspan(p.firstUse, p.useCount); }

std::vector<Stage> CompiledPlan::stages() const {
  std::vector<Stage> stages;
  stages.reserve(pipelines_.size());
  for (const Pipeline& p : pipelines_) stages.push_back({p.after, usesOf(p)});
  for (const Release& r : releases_) stages[r.pipeline].releases |= uint64_t{1} << r.table;
  return stages;
}

size_t CompiledPlan::codeBytes() const {
  size_t bytes = 0;
  for (const Pipeline& p : pipelines_) bytes += p.code->code().codeBytes;
  return bytes;
}

void CompiledPlan::finish(const Finish& f, std::byte* state, WorkerPool& pool) const {
  if (f.kind == Finish::Kind::DirectKey) {
    const DenseAccess& table = reinterpret_cast<const DenseTableBase*>(state + f.rowsAt)->access;
    pool.parallelFor(table.count, 1 << 12, [&](unsigned, uint64_t begin, uint64_t end) {
      for (; begin < end; ++begin) {
        const uint64_t key = begin / f.below % f.width;
        std::memcpy(table.entries + begin * f.stride + f.to, &key, f.bytes);
      }
    });
    return;
  }
  if (f.kind == Finish::Kind::Key) {
    for (uint32_t i = 0; i < f.count; ++i) {
      const uint64_t key = i / f.below % f.width;
      std::memcpy(state + f.rowsAt + size_t{i} * f.stride + f.to, &key, sizeof key);
    }
    return;
  }
  const RowList& rows = reinterpret_cast<const RowStore*>(state + f.rowsAt)->rows();
  if (rows.size() > 1) throw std::runtime_error("a subquery that has to have one row has " + std::to_string(rows.size()));
  if (rows.size()) std::memcpy(state + f.to, rows.data()[0], f.stride);
}

Result CompiledPlan::run(std::span<const TableData> tables, std::span<const ParameterValue> parameters, WorkerPool& pool) const {
  for (const Input& i : inputs_)
    if (i.table >= tables.size() || tables[i.table].schema != i.schema || tables[i.table].rows > i.maxRows)
      throw std::invalid_argument("the plan was compiled for another table");
  QueryState state(layout_);
  for (const Bound& b : bounds_) {
    if (b.parameter.index >= parameters.size()) throw std::invalid_argument(std::format("parameter {} has no value", b.parameter.index + 1));
    const auto [value, null] = parameters[b.parameter.index];
    const bool fits = null ? b.parameter.nullable : b.parameter.type.kind == Type::Kind::Double || (value >= std::max(b.parameter.lo, -INT64_MAX) && value <= b.parameter.hi);
    if (!fits) throw std::invalid_argument(std::format("parameter {} is outside of its range", b.parameter.index + 1));
    const uint64_t encoded = null ? 0 : static_cast<uint64_t>(value) - b.base;
    std::memcpy(state.memory() + layout_.offsetOf(b.slot), &encoded, sizeof encoded);
  }
  for (uint32_t i = 0; i < pipelines_.size(); ++i) {
    const Pipeline& p = pipelines_[i];
    for (const Reserve& r : reserves_) {
      if (r.pipeline != i) continue;
      uint64_t count = r.count;
      if (r.by != Reserve::By::Count) {
        uint64_t largest;
        if (r.by == Reserve::By::Rows) largest = r.source.largest(state.memory(), r.field, pool);
        else largest = tables[r.from].largest ? tables[r.from].largest[r.field] : tables[r.from].schema->columns[r.field].max;
        count = std::min(count, ir::addSaturating(std::max(largest, r.atLeast), r.more));
      }
      if (multiplySaturating(count, r.stride) > memoryLimit() - std::min(memoryInUse(), memoryLimit())) throw std::runtime_error("the query needs too much memory");
      state[r.table].reserve(count, r.stride, pool);
    }
    Status status;
    if (p.table != kNone) {
      status = p.code->run(tables[p.table].columns, tables[p.table].rows, state.memory(), pool);
    } else {
      const RowList rows = sources_[p.source].list(state.memory(), tables, pool);
      const void* const addresses = rows.data();
      status = p.code->run(&addresses, rows.size(), state.memory(), pool);
    }
    if (status == Status::Overflow) throw std::overflow_error("a number exceeds 64 bits");
    if (status == Status::Full) throw std::runtime_error("the query needs too much memory");
    if (status == Status::Repeated) throw std::runtime_error("a join key is not unique");
    for (const Finish& f : finishes_)
      if (f.pipeline == i) finish(f, state.memory(), pool);
    for (const Release& r : releases_) {
      if (r.pipeline != i) continue;
      switch (r.kind) {
      case Release::Kind::Hashed: state.release(r.hashed); break;
      case Release::Kind::Rows: state[r.rows].release(); break;
      case Release::Kind::Direct: state[r.direct].release();
      }
    }
  }
  return output_.run(state.memory(), tables, pool);
}

} // namespace umb::plan
