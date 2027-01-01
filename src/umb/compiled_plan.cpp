#include "umb/compiled_plan.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <utility>

namespace umb::plan {

using ir::CompileError;

namespace {

template <class... F>
struct Overloaded : F... {
  using F::operator()...;
};

/// f of what the variant holds. std::visit does the same with a call that cannot be inlined.
template <size_t I = 0, class... T, class F>
decltype(auto) match(const std::variant<T...>& v, F&& f) {
  if constexpr (I + 1 == sizeof...(T)) return f(*std::get_if<I>(&v));
  else if (v.index() == I) return f(*std::get_if<I>(&v));
  else return match<I + 1>(v, std::forward<F>(f));
}

const char* nameOf(const Node& node) {
  constexpr const char* kNames[]{"scan", "filter", "project", "hash build", "hash probe", "aggregate", "group join", "top k", "output"};
  static_assert(std::size(kNames) == std::variant_size_v<Node>);
  return kNames[node.index()];
}
const char* nameOf(BinaryOp op) {
  switch (op) {
  case BinaryOp::Add: return "+";
  case BinaryOp::Sub: return "-";
  case BinaryOp::Mul: return "*";
  case BinaryOp::Less: return "<";
  case BinaryOp::LessEqual: return "<=";
  case BinaryOp::Equal: return "=";
  case BinaryOp::NotEqual: return "<>";
  }
  return "?";
}

/// Fields are as narrow as their values allow.
uint8_t bytesFor(uint64_t largest) { return largest <= UINT8_MAX ? 1 : largest <= UINT16_MAX ? 2 : largest <= UINT32_MAX ? 4 : 8; }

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
class CompiledPlan::Planner {
public:
  Planner(CompiledPlan& result, const Plan& plan, std::span<const TableData> tables, std::pmr::memory_resource* scratch)
      : result_(result), plan_(plan), tables_(tables), nodes_(plan.nodes.size(), scratch), exprs_(plan.exprs.size(), scratch),
        columns_(plan.columns.size(), scratch), pipes_(scratch), chain_(scratch), sums_(scratch), predicates_(scratch) {
    if (std::max({plan.nodes.size(), plan.exprs.size(), plan.columns.size()}) > kMaxItems) throw CompileError("the plan is too large");
    pipes_.reserve(8);
    chain_.reserve(plan.nodes.size());
    sums_.reserve(8);
  }

  void compile(Compiler& compiler, Strategy strategy) {
    findPipelines();
    resolveAll();
    for (uint32_t i = 0; i < pipes_.size(); ++i) check(i);
    layOut();
    planOutput();
    result_.pipelines_.reserve(pipes_.size());
    for (const Pipe& p : pipes_) result_.pipelines_.push_back({{}, tables_[p.table], p.after, p.firstUse, p.useCount});
    checkSchedule(result_.stages());

    ir::SumBounds bounds;
    for (uint32_t i = 0; i < pipes_.size(); ++i) {
      const TableData& table = tables_[pipes_[i].table];
      result_.pipelines_[i].code.emplace(compiler.build(kTables[pipes_[i].table].name, table.rows, strategy, &bounds,
                                                        [&](ir::Function& fn) { translate(i, fn); }));
    }
  }

private:
  static constexpr size_t kMaxItems = 1024;
  static constexpr uint32_t kMaxDepth = 256; // of expressions in each other, so that recursion ends in time
  static constexpr uint64_t kMaxGroups = 1 << 16;
  static constexpr uint32_t kNone = UINT32_MAX;

  enum class State : uint8_t { New, Open, Done };
  struct NodeInfo {
    State state = State::New;
    uint32_t pipe = kNone;    // the one that it ends
    uint32_t reachedIn = 0;   // the last pass that came by, see pass_
    uint32_t firstColumn = kNone, lastColumn = kNone; // those that somebody needs
    ir::ValueId entry{kNone}; // address of what a probe has found
  };
  /// What is known about the value of an expression or a column.
  struct Info {
    State state = State::New; // Done if somebody needs it
    Type type;
    ir::Range range{0, 0};
    uint32_t depth = 0;
    uint32_t seenIn = 0, madeIn = 0; // passes that have checked it and that have made `value`
    ir::ValueId value{kNone};
  };
  struct ColumnInfo : Info {
    uint32_t next = kNone; // of the same node
    Handle field;          // of a HashBuild: where the entry keeps it
    uint32_t sum = kNone;  // of an aggregation: position in sums_
  };
  struct Pipe {
    NodeId sink;
    uint32_t table = 0;                     // that it scans
    uint32_t firstNode = 0, nodeCount = 0;  // in chain_, from the scan to the last one before the sink
    uint64_t after = 0;
    uint32_t firstUse = 0, useCount = 0;    // in uses_ of the result
    uint32_t firstSum = 0, sumCount = 0;    // in sums_
    Handle rows;                            // how many rows each group stands for
    uint64_t groups = 1;
    bool wide = false;                      // HashBuild: the keys need 64 bits
    HashTableSlot<void> entries;            // HashBuild
    Handle key;                             // of its entries
    GroupsSlot array;                       // Aggregate with keys
  };
  struct Sum {
    ExprId argument;
    Handle field;
  };

  // ---- Errors and access by position --------------------------------------------------------------

  /// `at_` is the node that is being looked at.
  [[noreturn]] void fail(const std::string& what) const {
    throw CompileError(at_.index < plan_.nodes.size() ? std::format("node {} ({}): {}", at_.index, nameOf(plan_.nodes[at_.index]), what) : what);
  }
  template <class T, class Id>
  const T& get(const std::pmr::vector<T>& all, Id id) const {
    if (id.index >= all.size()) [[unlikely]] missing(id.index);
    return all[id.index];
  }
  [[noreturn]] void missing(uint32_t index) const { fail(std::format("there is no number {} in the plan", index)); }
  const Node& node(NodeId id) const { return get(plan_.nodes, id); }
  template <class T>
  std::span<const T> items(const std::pmr::vector<T>& all, List<T> list) const {
    if (list.first > all.size() || list.count > all.size() - list.first) fail("a list ends behind the plan");
    return std::span(all).subspan(list.first, list.count);
  }
  std::span<const NodeId> chain(const Pipe& p) const { return std::span(chain_).subspan(p.firstNode, p.nodeCount); }
  std::span<Sum> sums(const Pipe& p) { return std::span(sums_).subspan(p.firstSum, p.sumCount); }
  template <class F>
  void forEachColumn(NodeId id, F&& f) {
    for (uint32_t c = nodes_[id.index].firstColumn; c != kNone; c = columns_[c].next) f(plan_.columns[c], columns_[c]);
  }

  // ---- Pipelines ----------------------------------------------------------------------------------

  void findPipelines() {
    const auto* output = plan_.output.index < plan_.nodes.size() ? std::get_if<Output>(&node(plan_.output)) : nullptr;
    if (!output) fail("the plan has to end with an output");
    at_ = plan_.output;
    source_ = output->input;
    if (const auto* top = std::get_if<TopK>(&node(source_))) at_ = source_, source_ = top->input;
    const Node& from = node(source_);
    at_ = source_;
    if (!std::holds_alternative<Aggregate>(from) && !std::holds_alternative<GroupJoin>(from))
      fail("only the rows of an aggregate or a group join can be the result so far");
    visit(source_);
  }

  /// Comes back after everything that the node needs, so pipelines are found in an order in which they can run.
  void visit(NodeId id) {
    const Node& n = node(id);
    NodeInfo& info = nodes_[id.index];
    if (info.state == State::Done) return;
    at_ = id;
    if (info.state == State::Open) fail("needs its own result");
    info.state = State::Open;
    const NodeId* input = nullptr;
    const NodeId* build = nullptr;
    match(n, Overloaded{[](const Scan&) {},
                          [&](const auto& x) {
                            input = &x.input;
                            if constexpr (requires { x.build; }) build = &x.build;
                          }});
    if (input) visit(*input);
    if (build) visit(*build);
    info.state = State::Done;
    at_ = id;
    if (std::holds_alternative<HashBuild>(n) || std::holds_alternative<Aggregate>(n) || std::holds_alternative<GroupJoin>(n))
      endPipeline(id, *input, build);
  }

  void endPipeline(NodeId sink, NodeId input, const NodeId* build) {
    const auto number = static_cast<uint32_t>(pipes_.size());
    if (number == 64) fail("the plan has too many pipelines");
    Pipe p{.sink = sink, .firstNode = static_cast<uint32_t>(chain_.size())};
    std::pmr::vector<TableUse>& uses = result_.uses_;
    const auto firstUse = static_cast<uint32_t>(uses.size());
    const auto use = [&](NodeId table, Access access) {
      if (!std::holds_alternative<HashBuild>(node(table))) fail(std::format("needs a hash build to look into, not a {}", nameOf(node(table))));
      const uint32_t filledBy = nodes_[table.index].pipe;
      uses.push_back({filledBy, access});
      p.after |= uint64_t{1} << filledBy | pipes_[filledBy].after;
    };
    for (NodeId id = input;; ) {
      at_ = id;
      const Node& n = node(id);
      chain_.push_back(id);
      if (const auto* scan = std::get_if<Scan>(&n)) {
        if (scan->table >= std::min(kTables.size(), tables_.size())) fail("there is no such table");
        p.table = scan->table;
        break;
      }
      if (const auto* filter = std::get_if<Filter>(&n)) id = filter->input;
      else if (const auto* project = std::get_if<Project>(&n)) id = project->input;
      else if (const auto* probe = std::get_if<HashProbe>(&n)) use(probe->build, Access::Read), id = probe->input;
      else fail("its rows can only be the result so far, not the input of another node");
    }
    at_ = sink;
    if (build) use(*build, Access::Update);
    else if (std::holds_alternative<HashBuild>(node(sink))) uses.push_back({number, Access::Write});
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
    for (ColumnId c : items(plan_.columnLists, output.columns)) resolveResult(c);
    if (const auto* top = std::get_if<TopK>(&node(output.input))) {
      at_ = output.input;
      for (const SortKey& k : items(plan_.sortKeys, top->order)) resolveResult(k.column);
    }
    for (const Pipe& p : pipes_) {
      for (NodeId id : chain(p)) {
        at_ = id;
        if (const auto* filter = std::get_if<Filter>(&node(id))) {
          for (ExprId e : items(plan_.exprLists, filter->predicates))
            if (const Type t = resolve(e).type; t.kind != Type::Kind::Bool) fail(std::format("a {} is not a condition", toString(t)));
        } else if (const auto* probe = std::get_if<HashProbe>(&node(id))) {
          resolveKey(probe->key);
        }
      }
      at_ = p.sink;
      match(node(p.sink), Overloaded{[&](const HashBuild& b) { resolveKey(b.key); },
                            [&](const GroupJoin& j) { resolveKey(j.key); },
                            [&](const Aggregate& a) { for (ExprId e : items(plan_.exprLists, a.keys)) resolveKey(e); },
                            [](const auto&) {}});
    }
    for (uint32_t c = 0; c < columns_.size(); ++c) {
      if (columns_[c].state != State::Done) continue;
      NodeInfo& n = nodes_[plan_.columns[c].node.index];
      (n.firstColumn == kNone ? n.firstColumn : columns_[n.lastColumn].next) = c;
      n.lastColumn = c;
    }
  }
  void resolveResult(ColumnId id) {
    if (get(plan_.columns, id).node != source_) fail(std::format("column {} is not in the rows of node {}", id.index, source_.index));
    resolve(id);
  }
  /// A value that fits a register.
  const Info& resolveKey(ExprId id) {
    const Info& info = resolve(id);
    if (info.type.kind == Type::Kind::Bool || info.type.kind == Type::Kind::String)
      fail(std::format("a {} can only be used in a filter so far", toString(info.type)));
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
    const Expr& expr = get(plan_.exprs, id);
    Info& info = exprs_[id.index];
    if (info.state == State::Done) return info;
    open(info);
    uint32_t depth = 0;
    match(expr, Overloaded{[&](const Constant& c) { info.type = c.type, info.range = {c.raw[0], c.raw[0]}; },
                          [&](const ColumnRef& r) {
                            const Info& from = resolve(r.column);
                            info.type = from.type, info.range = from.range, depth = from.depth;
                          },
                          [&](const Binary& b) {
                            const Info &x = resolve(b.a), &y = resolve(b.b);
                            depth = std::max(x.depth, y.depth);
                            resolve(b, x, y, info);
                          }});
    close(info, depth);
    return info;
  }

  void resolve(const Binary& b, const Info& x, const Info& y, Info& info) const {
    const auto refuse = [&] { fail(std::format("there is no {} {} {}", toString(x.type), nameOf(b.op), toString(y.type))); };
    if (b.op >= BinaryOp::Less) {
      const Type::Kind kind = x.type.kind;
      if (x.type != y.type || kind == Type::Kind::Bool || kind == Type::Kind::Double || kind == Type::Kind::Count) refuse();
      const auto isConstant = [&](ExprId e) { return std::holds_alternative<Constant>(plan_.exprs[e.index]); };
      if (kind == Type::Kind::String && (b.op != BinaryOp::Equal || isConstant(b.a) || !isConstant(b.b)))
        fail("a string can only be equal to a constant so far");
      info.type = {.kind = Type::Kind::Bool};
      info.range = {0, 1};
      return;
    }
    if (x.type.kind != Type::Kind::Decimal || y.type.kind != Type::Kind::Decimal) refuse();
    const unsigned scale = b.op == BinaryOp::Mul ? x.type.scale + y.type.scale : x.type.scale;
    if ((b.op != BinaryOp::Mul && x.type.scale != y.type.scale) || scale > 18) refuse();
    info.type = {.kind = Type::Kind::Decimal, .scale = static_cast<uint8_t>(scale)};
    try {
      info.range = b.op == BinaryOp::Add ? ir::sumOf(x.range, y.range) : b.op == BinaryOp::Sub ? ir::differenceOf(x.range, y.range) : ir::productOf(x.range, y.range);
    } catch (const CompileError& e) {
      fail(e.what());
    }
  }

  const Info& resolve(ColumnId id) {
    const Column& column = get(plan_.columns, id);
    ColumnInfo& info = columns_[id.index];
    if (info.state == State::Done) return info;
    open(info);
    const Node& from = node(column.node);
    uint32_t depth = 0;
    const auto take = [&](const Info& other) { info.type = other.type, info.range = other.range, depth = other.depth; };
    const auto expect = [&](bool fits) {
      if (!fits) fail(std::format("column {} does not suit node {}, a {}", id.index, column.node.index, nameOf(from)));
    };
    match(column.value, Overloaded{
        [&](const TableColumn& c) {
          const auto* scan = std::get_if<Scan>(&from);
          expect(scan && scan->table < kTables.size() && c.index < kTables[scan->table].columns.size());
          const ColumnSchema& schema = kTables[scan->table].columns[c.index];
          if (schema.type.kind == Type::Kind::Text) fail("text columns are only for handwritten plans so far");
          info.type = schema.type, info.range = {schema.min, schema.max};
        },
        [&](const Computed& c) {
          expect(std::holds_alternative<Project>(from) || std::holds_alternative<HashBuild>(from));
          take(resolveKey(c.value));
        },
        [&](const FromEntry& c) {
          const NodeId* build = nullptr;
          if (const auto* probe = std::get_if<HashProbe>(&from)) build = &probe->build;
          if (const auto* join = std::get_if<GroupJoin>(&from)) build = &join->build;
          expect(build);
          const Column& kept = get(plan_.columns, c.kept);
          if (kept.node != *build || !std::holds_alternative<Computed>(kept.value))
            fail(std::format("the entries of node {} do not keep column {}", build->index, c.kept.index));
          take(resolve(c.kept));
        },
        [&](const GroupKey& c) {
          const auto* aggregate = std::get_if<Aggregate>(&from);
          expect(aggregate && c.index < aggregate->keys.count);
          take(resolveKey(items(plan_.exprLists, aggregate->keys)[c.index]));
        },
        [&](const Aggregated& c) {
          expect(std::holds_alternative<Aggregate>(from) || std::holds_alternative<GroupJoin>(from));
          info.range = {0, UINT64_MAX};
          if (c.function == Function::CountRows) {
            info.type = typeOf<Count>();
            return;
          }
          const Info& argument = resolve(c.argument);
          if (argument.type.kind != Type::Kind::Decimal) fail(std::format("only decimals have a sum or an average, not a {}", toString(argument.type)));
          depth = argument.depth;
          info.type = c.function == Function::Sum ? argument.type : typeOf<double>();
        }});
    close(info, depth);
    return info;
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
      if (const auto* probe = std::get_if<HashProbe>(&node(id))) checkKey(probe->key, probe->build);
      if (std::holds_alternative<Project>(node(id))) forEachColumn(id, [&](const Column& c, ColumnInfo&) { see(std::get<Computed>(c.value).value); });
      nodes_[id.index].reachedIn = pass_;
    }
    at_ = p.sink;
    if (const auto* build = std::get_if<HashBuild>(&node(p.sink))) {
      see(build->key);
      p.wide |= exprs_[build->key.index].range.hi > UINT32_MAX;
      forEachColumn(p.sink, [&](const Column& c, ColumnInfo&) { see(std::get<Computed>(c.value).value); });
      return;
    }
    if (const auto* join = std::get_if<GroupJoin>(&node(p.sink))) {
      checkKey(join->key, join->build);
      nodes_[p.sink.index].reachedIn = pass_; // what the entry keeps can be aggregated, too
    } else {
      for (ExprId e : items(plan_.exprLists, std::get<Aggregate>(node(p.sink)).keys)) {
        see(e);
        const ir::Range r = exprs_[e.index].range;
        if (r.hi - r.lo >= kMaxGroups || (p.groups *= r.hi - r.lo + 1) > kMaxGroups) fail("the keys have too many values for an array of groups");
      }
    }
    p.firstSum = static_cast<uint32_t>(sums_.size());
    forEachColumn(p.sink, [&](const Column& c, ColumnInfo& info) {
      const auto* aggregated = std::get_if<Aggregated>(&c.value);
      if (!aggregated || aggregated->function == Function::CountRows) return;
      see(aggregated->argument);
      info.sum = p.firstSum; // an average and a sum of the same values share it
      while (info.sum < sums_.size() && sums_[info.sum].argument != aggregated->argument) ++info.sum;
      if (info.sum == sums_.size()) sums_.push_back({aggregated->argument, {}});
    });
    p.sumCount = static_cast<uint32_t>(sums_.size()) - p.firstSum;
  }
  void checkKey(ExprId key, NodeId build) {
    see(key);
    const Info &mine = exprs_[key.index], &theirs = exprs_[std::get<HashBuild>(node(build)).key.index];
    if (mine.type != theirs.type)
      fail(std::format("looks for a {} in a table with a {} (node {})", toString(mine.type), toString(theirs.type), build.index));
    pipes_[nodes_[build.index].pipe].wide |= mine.range.hi > UINT32_MAX;
  }

  void see(ExprId id) {
    if (std::exchange(exprs_[id.index].seenIn, pass_) == pass_) return;
    match(plan_.exprs[id.index], Overloaded{[](const Constant&) {}, [&](const ColumnRef& r) { see(r.column); }, [&](const Binary& b) { see(b.a), see(b.b); }});
  }
  void see(ColumnId id) const {
    const Column& c = plan_.columns[id.index];
    if (nodes_[c.node.index].reachedIn != pass_ || std::holds_alternative<Aggregated>(c.value))
      fail(std::format("column {} of node {} is not available here", id.index, c.node.index));
  }

  // ---- Layouts ------------------------------------------------------------------------------------

  void layOut() {
    for (Pipe& p : pipes_) {
      at_ = p.sink;
      if (const auto* build = std::get_if<HashBuild>(&node(p.sink))) layOutEntry(p, *build);
      else if (const auto* aggregate = std::get_if<Aggregate>(&node(p.sink))) layOutGroups(p, *aggregate);
    }
    result_.layout_.freeze();
  }

  void layOutEntry(Pipe& p, const HashBuild& build) {
    Layout entry(&result_.memory_);
    const uint8_t keyBytes = p.wide ? sizeof(uint64_t) : sizeof(uint32_t);
    entry.addField(sizeof(EntryHeader::next), alignof(EntryHeader));
    p.key = entry.addField(keyBytes, alignof(EntryHeader));
    // In this order, small fields can share a word with the key.
    for (uint32_t bytes : {4, 2, 1, 8})
      forEachColumn(p.sink, [&](const Column& c, ColumnInfo& info) {
        if (std::get<Computed>(c.value).value == build.key) info.field = p.key;
        else if (bytesFor(info.range.hi) == bytes) info.field = entry.addField(bytes, bytes);
      });
    if (const auto* join = std::get_if<GroupJoin>(&node(source_)); join && join->build == p.sink) {
      Pipe& aggregating = pipes_.back(); // the source is what was visited last
      for (Sum& s : sums(aggregating)) s.field = entry.addAggregate(kAddition);
      aggregating.rows = entry.addAggregate(kAddition);
    }
    p.entries = result_.layout_.addHashTable(std::move(entry), keyBytes);
    // The result reads the last table. All others go when the last pipeline that looks into them is done.
    const uint32_t number = nodes_[p.sink.index].pipe;
    uint32_t last = 0;
    bool updated = false;
    for (uint32_t i = 0; i < pipes_.size(); ++i)
      for (const TableUse& use : std::span(result_.uses_).subspan(pipes_[i].firstUse, pipes_[i].useCount))
        if (use.table == number) last = i, updated |= use.access == Access::Update;
    if (!updated) result_.releases_.push_back({last, number, p.entries});
  }

  void layOutGroups(Pipe& p, const Aggregate& aggregate) {
    if (!aggregate.keys.count) {
      for (Sum& s : sums(p)) s.field = result_.layout_.addAggregate(kAddition);
      p.rows = result_.layout_.addAggregate(kAddition);
      return;
    }
    Layout group(&result_.memory_);
    for (Sum& s : sums(p)) s.field = group.addAggregate(kAddition);
    p.rows = group.addAggregate(kAddition);
    // A power of two, so that a shift finds the group.
    group.freeze(static_cast<uint32_t>(std::min<size_t>(std::bit_ceil((p.sumCount + 1) * sizeof(uint64_t)), kCacheLine)));
    p.array = result_.layout_.groups(std::move(group), p.groups);
  }

  // ---- The result ---------------------------------------------------------------------------------

  void planOutput() {
    OutputStep& out = result_.output_;
    const Output& output = std::get<Output>(plan_.nodes[plan_.output.index]);
    const Pipe& p = pipes_.back();
    out.rowsAt = offsetOf(p, p.rows);
    if (const auto* join = std::get_if<GroupJoin>(&node(source_))) {
      out.source = OutputStep::Source::Entries;
      out.offset = result_.layout_[pipes_[nodes_[join->build.index].pipe].entries].offset;
    } else if (std::get<Aggregate>(node(source_)).keys.count) {
      const StateLayout::Groups& groups = result_.layout_[p.array];
      out.source = OutputStep::Source::Groups;
      out.offset = groups.offset, out.stride = groups.group.stride(), out.count = groups.count;
    }
    const auto columns = items(plan_.columnLists, output.columns);
    out.types.reserve(columns.size());
    out.columns.reserve(columns.size());
    for (ColumnId c : columns) {
      out.types.push_back(columns_[c.index].type);
      out.columns.push_back(fieldOf(c));
    }
    if (const auto* top = std::get_if<TopK>(&node(output.input))) {
      out.limit = top->limit;
      out.order.reserve(top->order.count);
      for (const SortKey& k : items(plan_.sortKeys, top->order)) out.order.push_back({fieldOf(k.column), k.descending});
    }
  }

  /// Where an aggregate lies in the group, in the entry or, if it is a single one, in the state.
  uint32_t offsetOf(const Pipe& p, const Handle& aggregate) const {
    if (const auto* join = std::get_if<GroupJoin>(&node(p.sink)))
      return result_.layout_[pipes_[nodes_[join->build.index].pipe].entries].entry.offsetOf(aggregate);
    if (std::get<Aggregate>(node(p.sink)).keys.count) return result_.layout_[p.array].group.offsetOf(aggregate);
    return result_.layout_.offsetOf(aggregate);
  }

  OutputStep::Field fieldOf(ColumnId id) const {
    const ColumnInfo& info = columns_[id.index];
    const Pipe& p = pipes_.back();
    OutputStep::Field field;
    match(plan_.columns[id.index].value, Overloaded{
        [&](const Aggregated& c) {
          field.offset = offsetOf(p, c.function == Function::CountRows ? p.rows : sums_[info.sum].field);
          field.nullable = c.function != Function::CountRows && result_.output_.source == OutputStep::Source::Single;
          if (c.function != Function::Average) return;
          field.kind = OutputStep::Field::Kind::Average;
          field.unit = std::pow(10.0, exprs_[c.argument.index].type.scale);
        },
        [&](const GroupKey& c) {
          const auto keys = items(plan_.exprLists, std::get<Aggregate>(node(source_)).keys);
          const auto width = [&](ExprId e) { return exprs_[e.index].range.hi - exprs_[e.index].range.lo + 1; };
          field.kind = OutputStep::Field::Kind::GroupKey;
          field.lo = info.range.lo;
          field.width = width(keys[c.index]);
          for (ExprId e : keys.subspan(c.index + 1)) field.below *= width(e);
        },
        [&](const FromEntry& c) {
          const Pipe& filling = pipes_[nodes_[plan_.columns[c.kept.index].node.index].pipe];
          const ColumnInfo& kept = columns_[c.kept.index];
          field.offset = result_.layout_[filling.entries].entry.offsetOf(kept.field);
          field.bytes = bytesOf(filling, c.kept);
        },
        [](const auto&) {}});
    return field;
  }
  /// Size of a field of an entry.
  uint8_t bytesOf(const Pipe& filling, ColumnId kept) const {
    if (std::get<Computed>(plan_.columns[kept.index].value).value == std::get<HashBuild>(node(filling.sink)).key) return filling.wide ? 8 : 4;
    return bytesFor(columns_[kept.index].range.hi);
  }

  // ---- Code ---------------------------------------------------------------------------------------

  void translate(uint32_t number, ir::Function& fn) {
    const Pipe& p = pipes_[number];
    pass_ = static_cast<uint32_t>(pipes_.size()) + number + 1;
    fn_ = &fn;
    const auto lookup = [&](NodeId id, NodeId build, ExprId key) {
      const StateLayout::Table& table = result_.layout_[pipes_[nodes_[build.index].pipe].entries];
      const ir::ValueId wanted = valueOf(key);
      return nodes_[id.index].entry = fn.lookup(table.offset, table.entry.stride(), wanted, table.keyBytes);
    };
    for (NodeId id : chain(p)) {
      at_ = id;
      if (const auto* filter = std::get_if<Filter>(&node(id))) {
        predicates_.clear();
        for (ExprId e : items(plan_.exprLists, filter->predicates)) addPredicate(e);
        fn.filter(predicates_);
      } else if (const auto* probe = std::get_if<HashProbe>(&node(id))) {
        lookup(id, probe->build, probe->key);
      }
    }
    at_ = p.sink;
    if (const auto* build = std::get_if<HashBuild>(&node(p.sink))) {
      const StateLayout::Table& table = result_.layout_[p.entries];
      const ir::ValueId entry = fn.insert(table.offset, table.entry.stride(), table.keyBytes);
      fn.store(entry, table.entry.offsetOf(p.key), table.keyBytes, valueOf(build->key));
      forEachColumn(p.sink, [&](const Column& c, ColumnInfo& info) {
        const ExprId value = std::get<Computed>(c.value).value;
        if (value != build->key) fn.store(entry, table.entry.offsetOf(info.field), bytesFor(info.range.hi), valueOf(value));
      });
      return;
    }
    ir::ValueId target{ir::kFrame};
    if (const auto* join = std::get_if<GroupJoin>(&node(p.sink))) target = lookup(p.sink, join->build, join->key);
    else if (const auto keys = items(plan_.exprLists, std::get<Aggregate>(node(p.sink)).keys); !keys.empty()) {
      const StateLayout::Groups& groups = result_.layout_[p.array];
      ir::ValueId index = valueOf(keys[0]);
      for (ExprId e : keys.subspan(1)) {
        const ir::ValueId key = valueOf(e);
        index = fn.add(fn.mul(index, fn.constant(fn.range(key).hi - fn.range(key).lo + 1)), key);
      }
      target = fn.element(index, groups.offset, groups.group.stride(), groups.count);
    }
    for (const Sum& s : sums(p)) fn.sum(target, offsetOf(p, s.field), valueOf(s.argument));
    fn.count(target, offsetOf(p, p.rows));
  }

  void addPredicate(ExprId id) {
    const auto* b = std::get_if<Binary>(&plan_.exprs[id.index]);
    if (b && exprs_[b->a.index].type.kind == Type::Kind::String) { // both words have to be the same
      const uint32_t column = tableColumn(b->a);
      const auto& words = std::get<Constant>(plan_.exprs[b->b.index]).raw;
      for (uint32_t i = 0; i < words.size(); ++i)
        predicates_.push_back(fn_->inRange(fn_->load(column, sizeof(uint64_t), {0, UINT64_MAX}, i * sizeof(uint64_t)), {words[i], words[i]}));
      return;
    }
    predicates_.push_back(valueOf(id));
  }
  /// Strings are only in tables.
  uint32_t tableColumn(ExprId id) const {
    return std::get<TableColumn>(plan_.columns[std::get<ColumnRef>(plan_.exprs[id.index]).column.index].value).index;
  }

  /// Computes each value when it is needed first. There are no branches within a pipeline, so it is there from then on.
  ir::ValueId valueOf(ExprId id) {
    Info& info = exprs_[id.index];
    if (std::exchange(info.madeIn, pass_) == pass_) return info.value;
    return info.value = match(plan_.exprs[id.index], Overloaded{
        [&](const Constant& c) { return fn_->constant(c.raw[0]); },
        [&](const ColumnRef& r) { return valueOf(r.column); },
        [&](const Binary& b) {
          const ir::ValueId x = valueOf(b.a), y = valueOf(b.b);
          switch (b.op) {
          case BinaryOp::Add: return fn_->add(x, y);
          case BinaryOp::Sub: return fn_->sub(x, y);
          case BinaryOp::Mul: return fn_->mul(x, y);
          case BinaryOp::Less: return fn_->compare(ir::Relation::Less, x, y);
          case BinaryOp::LessEqual: return fn_->compare(ir::Relation::LessEqual, x, y);
          case BinaryOp::Equal: return fn_->compare(ir::Relation::Equal, x, y);
          case BinaryOp::NotEqual: return fn_->compare(ir::Relation::NotEqual, x, y);
          }
          std::unreachable();
        }});
  }
  ir::ValueId valueOf(ColumnId id) {
    ColumnInfo& info = columns_[id.index];
    if (std::exchange(info.madeIn, pass_) == pass_) return info.value;
    const Column& column = plan_.columns[id.index];
    return info.value = match(column.value, Overloaded{
        [&](const TableColumn& c) {
          const ColumnSchema& schema = kTables[std::get<Scan>(node(column.node)).table].columns[c.index];
          return fn_->load(c.index, schema.bytes, info.range);
        },
        [&](const Computed& c) { return valueOf(c.value); },
        [&](const FromEntry& c) {
          if (info.range.isPoint()) return fn_->constant(info.range.lo);
          const Pipe& filling = pipes_[nodes_[plan_.columns[c.kept.index].node.index].pipe];
          return fn_->field(nodes_[column.node.index].entry, result_.layout_[filling.entries].entry.offsetOf(columns_[c.kept.index].field),
                            bytesOf(filling, c.kept), info.range);
        },
        [](const auto&) -> ir::ValueId { std::unreachable(); }}); // checked before
  }

  CompiledPlan& result_;
  const Plan& plan_;
  const std::span<const TableData> tables_;
  std::pmr::vector<NodeInfo> nodes_;
  std::pmr::vector<Info> exprs_;
  std::pmr::vector<ColumnInfo> columns_;
  std::pmr::vector<Pipe> pipes_;
  std::pmr::vector<NodeId> chain_;
  std::pmr::vector<Sum> sums_;
  std::pmr::vector<ir::ValueId> predicates_;
  NodeId at_;
  NodeId source_;      // whose rows are the result
  uint32_t depth_ = 0; // of the recursion in resolve
  uint32_t pass_ = 0;  // one for each time that `check` or `translate` goes through a pipeline
  ir::Function* fn_ = nullptr;
};

CompiledPlan::CompiledPlan(Compiler& compiler, const Plan& plan, std::span<const TableData> tables, Strategy strategy) {
  std::array<std::byte, 8192> buffer;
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

Result CompiledPlan::run(WorkerPool& pool) const {
  QueryState state(layout_);
  for (uint32_t i = 0; i < pipelines_.size(); ++i) {
    const Pipeline& p = pipelines_[i];
    if (p.code->run(p.table.columns, p.table.rows, state.memory(), pool) != Status::Ok) throw std::overflow_error("a sum exceeds 64 bits");
    for (const Release& r : releases_)
      if (r.pipeline == i) state.release(r.slot);
  }
  return output_.run(state.memory(), pool);
}

} // namespace umb::plan
