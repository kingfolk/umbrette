#include "sql/planner.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <format>

#include "umb/memory.h"

namespace umb::sql {

using namespace plan;
using plan::Scan; // and not that of handwritten plans
using Kind = Ex::Kind;
using TypeKind = Type::Kind;
using Exs = std::pmr::vector<const Ex*>;

namespace {

constexpr double kMaxGroupsInArray = 1 << 14; // each worker has an array
constexpr double kFewGroups = 1 << 12;        // for which such arrays are always good
constexpr double kFewRows = 1000;
constexpr double kMost = .9;            // of the rows
constexpr double kMisprediction = 5;    // nanoseconds
constexpr double kSmallTable = 1 << 18; // bytes, which fit a cache in any case
constexpr double kRowsToAddUp = 4;       // for each possible group, if workers have arrays of their own, which are added up
constexpr double kContention = 50;       // nanoseconds until the next worker can add to the same entry, if all want to
constexpr double kToReadFirst = .8;      // nanoseconds for a branch on whether a row changes what its entry has
constexpr double kToAddUp = .07;         // nanoseconds for a byte in the arrays of workers, which are cleared and added up by all of them
constexpr double kFewerRows = 10;        // how many times as many rows a subquery reads as there are keys, to make only the groups for these
constexpr double kMostEmpty = 2;        // how many times as large as a hash table an array with all possible groups may be
constexpr double kGroupsOfWorker = 1 << 17; // that it finds in a hash table, see RowStore
constexpr double kManyGroups = 1 << 14;     // of which it should not look for those that have
constexpr double kToReadEntry = 3;          // nanoseconds, to see whether it is a group
constexpr double kRowsToLookFor = 4;        // fewer rows
constexpr uint32_t kMaxSearched = 12; // relations of one block

/// A value that both sides of a join have to have.
struct KeyPair {
  const Ex *probe, *build;
};

struct Pipe;
/// Where the values of some relations are in the rows of a pipeline.
struct Source {
  enum class Kind : uint8_t {
    Table, // in the table that it scans
    Entry, // in the entry that a probe has found
    Rows,  // in the rows of a Collect
    Groups,
    Block, // they have names of their own, but are the values of the block in the same rows
  };
  Kind kind;
  uint64_t relations;
  NodeId node;                        // that adds the columns
  NodeId build = {};                  // Entry: that keeps them
  Pipe* inner = nullptr;              // the pipeline that has made the entries, rows or groups; or the one of the block
  const Block* block = nullptr;
  bool optional = false;              // all can be null, because there was no partner
  uint32_t mark = UINT32_MAX;         // Entry: the relation for which only Found is there
  std::span<const KeyPair> pairs = {}; // Entry of an inner join, and Groups in the entries of one
  std::span<const Ex* const> keys = {}; // Groups
  uint64_t determined = 0;            // Groups: relations of which all rows of a group have the same one
  bool second = false;                // Groups: of groups
  Pipe* view = nullptr;               // Entry of groups: their pipeline as the probe sees it
};
/// A pipeline that is not finished.
struct Pipe {
  explicit Pipe(std::pmr::memory_resource* arena) : sources(arena), passed(arena), late(arena) {}
  Pipe(const Pipe&) = delete; // the copy would not be in the arena
  Pipe& operator=(const Pipe&) = default;
  NodeId node;
  std::pmr::vector<Source> sources;
  double rows = 0;         // estimated
  double perGroup = 1;     // rows in each group, if there are any
  uint64_t roots = 0;      // the relations of which no row comes twice
  bool multiplies = false; // a join finds several partners
  bool grows = false;      // so there can be more rows than in any table, also if they were kept since then
  bool scalar = false;     // there is one row, which another pipeline takes as parameters
  NodeId through = {UINT32_MAX}; // the probe that finds the rows, if they are entries of a table
  // If the rows are groups into which a probe can look: the node that has made them, and what was filtered since then.
  NodeId groups = {UINT32_MAX};
  std::pmr::vector<std::pair<Pipe*, const Ex*>> passed;
  Exs late; // conditions that its rows do not pass yet, but `rows` counts only those that do
  uint64_t relations() const {
    uint64_t all = 0;
    for (const Source& s : sources) all |= s.relations;
    return all;
  }
};

bool isDouble(const Ex* e) { return e->type.kind == TypeKind::Double; }
/// How many values there can be, or 0 if they do not fit 64 bits.
unsigned __int128 widthOf(const Ex* a, const Ex* b) {
  return static_cast<unsigned __int128>(static_cast<__int128>(std::max(a->hi, b->hi)) - std::min(a->lo, b->lo)) + 2; // also null
}

class Planner {
public:
  Planner(Query& query, const PlannerOptions& options, Plan& plan)
      : q_(query), x_(query.expressions), options_(options), plan_(plan), arena_(query.arena), lists_(arena_), patterns_(arena_), finished_(arena_), tables_(arena_), equal_(arena_) {}

  Strategy run() {
    Pipe* p = planBlock(*q_.root, true);
    std::pmr::vector<ColumnId> columns(arena_);
    for (const Ex* e : q_.root->select) columns.push_back(*ownColumn(*p, e));
    plan_.output = plan_.add(Output{top_.index != UINT32_MAX ? top_ : p->node, plan_.list(columns)});
    placeTables();
    // Selecting rows with vectors first is a detour if nearly all of them stay.
    const bool keepsMost = kept_ > filtered_ * kMost;
    if (filtered_ > 0) note("filters: keep {:.0f}% of the rows, so {}", 100 * kept_ / filtered_, keepsMost ? "they are tested in the loop" : "vectors select them first");
    return keepsMost ? Strategy::MergedBranch : Strategy::VectorFilter;
  }

private:
  template <class... A>
  void note(std::format_string<A...> text, A&&... args) const {
    if (options_.notes) options_.notes->push_back(std::format(text, std::forward<A>(args)...));
  }
  std::string nameOf(const Relation& r) const { return r.name.empty() ? std::format("subquery {}", r.id) : std::string(r.name); }
  Pipe* newPipe(const Pipe& p) { return &(*newPipe() = p); }
  Pipe* newPipe() { return new (arena_->allocate(sizeof(Pipe), alignof(Pipe))) Pipe(arena_); }
  template <class T>
  std::span<const T> keep(const std::pmr::vector<T>& v) {
    T* to = static_cast<T*>(arena_->allocate(v.size() * sizeof(T) + 1, alignof(T)));
    std::ranges::copy(v, to);
    return {to, v.size()};
  }

  // ---- Values ---------------------------------------------------------------------------------------

  Value of(ExprId id) { return {&plan_, id}; }
  /// A value that is the same in all rows, before the query has read any.
  ExprId fixed(const Ex* e) {
    if (e->kind == Kind::Parameter) return plan_.add(Expr(Parameter{e->column, e->type, e->lo, e->hi, e->nullable}));
    return plan_.add(Expr(Constant{e->type, {static_cast<uint64_t>(e->value)}, e->isNull}));
  }
  ExprId refer(ColumnId c, const Pipe& p) {
    if (p.through.index != UINT32_MAX) c = plan_.add(plan::Column{p.through, FromEntry{c}});
    return p.scalar ? plan_.add(Expr(Scalar{c})) : plan_.add(Expr(ColumnRef{c}));
  }

  /// Whether the value is null if all columns are that it uses.
  static bool isStrict(const Ex* e) {
    switch (e->kind) {
    case Kind::Column: return true;
    case Kind::Binary: return e->binary < BinaryOp::And && (isStrict(e->a) || isStrict(e->b));
    case Kind::Unary: return e->unary != UnaryOp::IsNull && isStrict(e->a);
    case Kind::Map:
    case Kind::Translated:
    case Kind::Test: return isStrict(e->a);
    case Kind::Aggregate: return e->function != Function::Count && e->function != Function::CountRows;
    default: return false;
    }
  }

  /// Whether it compares a column with something fixed that takes no more room than the answer. Then entries keep the column,
  /// which is enough for all comparisons with it and for itself.
  static bool isSmallComparison(const Ex* e) {
    if (e->kind != Kind::Binary || e->binary < BinaryOp::Less || e->binary >= BinaryOp::And) return false;
    const Ex* column = isFixed(e->b) ? e->a : e->b;
    return (isFixed(e->a) || isFixed(e->b)) && column->kind == Kind::Column && column->type.kind != TypeKind::Text && bytesOf(column) == 1;
  }

  /// The value in the rows of this pipeline. What it needs is added to the nodes before it, so nothing else is kept.
  ExprId value(Pipe& p, const Ex* e) {
    if (isFixed(e)) return fixed(e);
    if (e->kind == Kind::Scalar) return scalar(e);
    if (e->uses || e->aggregates)
      for (Source& s : p.sources) {
        switch (s.kind) {
        case Source::Kind::Table:
          if (e->kind == Kind::Column && e->uses == s.relations) return refer(plan_.add(plan::Column{s.node, TableColumn{e->column}}), p);
          break;
        case Source::Kind::Block:
          if (e->kind == Kind::Column && e->uses == s.relations) return value(*s.inner, s.block->select[e->column]);
          break;
        case Source::Kind::Entry:
          if (e->uses & ~s.relations || (e->aggregates && !hasGroups(*s.inner))) break;
          if (s.mark != UINT32_MAX) {
            if (e->kind == Kind::Column) return refer(plan_.add(plan::Column{s.node, Found{}}), p);
            break;
          }
          if (s.optional && !isStrict(e)) break;
          if (s.view) return value(*s.view, e);
          if (isSmallComparison(e)) break;
          for (const KeyPair& k : s.pairs) // it is at hand already
            if (k.build == e && k.probe->lo >= e->lo && k.probe->hi <= e->hi) return value(p, k.probe);
          return refer(plan_.add(plan::Column{s.node, FromEntry{keep(s.build, value(*s.inner, e), e)}}), p);
        case Source::Kind::Rows:
          if (e->uses & ~s.relations || (e->aggregates && !hasGroups(*s.inner))) break;
          return refer(plan_.add(plan::Column{s.node, Computed{value(*s.inner, e)}}), p);
        case Source::Kind::Groups: return ofGroup(p, s, e);
        }
      }
    return fromOperands(e, [&](const Ex* operand) { return value(p, operand); });
  }
  /// Whether there are aggregates in the rows of a pipeline.
  static bool hasGroups(const Pipe& p) {
    return std::ranges::any_of(p.sources, [](const Source& s) {
      return s.kind == Source::Kind::Groups || ((s.kind == Source::Kind::Entry || s.kind == Source::Kind::Rows) && hasGroups(*s.inner));
    });
  }
  template <class F>
  ExprId fromOperands(const Ex* e, F&& f) {
    switch (e->kind) {
    case Kind::Binary: {
      const ExprId a = f(e->a), b = f(e->b);
      return plan_.add(Expr(Binary{e->binary, a, b}));
    }
    case Kind::Unary: {
      const ExprId a = f(e->a);
      return plan_.add(Expr(Unary{e->unary, a, e->column}));
    }
    case Kind::Case: {
      const ExprId a = f(e->a), b = f(e->b), c = f(e->c);
      return plan_.add(Expr(Case{a, b, c}));
    }
    case Kind::Map: {
      const ExprId a = f(e->a);
      for (const auto& [known, bytes] : lists_)
        if (known == e) return plan_.add(Expr(Mapped{a, e->value, bytes, e->type}));
      lists_.push_back({e, plan_.list(e->bytes)});
      return plan_.add(Expr(Mapped{a, e->value, lists_.back().second, e->type}));
    }
    case Kind::Translated: {
      const ExprId a = f(e->a);
      return plan_.add(Expr(plan::Translated{a, e->translation, e->type}));
    }
    case Kind::Test: {
      const ExprId a = f(e->a);
      const auto* column = std::get_if<ColumnRef>(&plan_.exprs[a.index]);
      if (!column) throw SqlError("texts can only be compared with a pattern where their table is read");
      for (const auto& [known, pattern] : patterns_)
        if (known == e) return plan_.add(Expr(TextTest{column->column, pattern}));
      const ColumnId text = column->column; // adding can move it
      patterns_.push_back({e, plan_.add(*e->pattern)});
      return plan_.add(Expr(TextTest{text, patterns_.back().second}));
    }
    case Kind::Column: throw SqlError("a column is not available where it is needed");
    case Kind::Aggregate: throw SqlError("an aggregate is not available where it is needed");
    default: return fixed(e);
    }
  }

  /// A value that all rows of a group have in common.
  ExprId ofGroup(Pipe& p, Source& s, const Ex* e) {
    for (const KeyPair& k : s.pairs)
      if (k.probe == e) return value(p, k.build);
    const auto key = std::ranges::find(s.keys, e);
    if (key != s.keys.end()) return refer(plan_.add(plan::Column{s.node, GroupKey{static_cast<uint32_t>(key - s.keys.begin())}}), p);
    const auto aggregated = [&](Function f, ExprId argument) { return plan_.add(plan::Column{s.node, Aggregated{f, argument}}); };
    const auto counted = [&](ColumnId c) { return of(refer(c, p)).rescale(0).id(); }; // as a decimal
    if (e->kind == Kind::Aggregate) {
      const bool counts = e->function == Function::CountRows || e->function == Function::Count;
      if (s.second && !e->distinct) { // the first groups have a part of it
        if (e->function == Function::Average) {
          const Ex* sum = x_.toDouble(x_.aggregate(Function::Sum, e->a, false));
          const Ex* count = x_.toDouble(x_.aggregate(Function::Count, e->a, false));
          return value(p, x_.binary(BinaryOp::Div, sum, count));
        }
        const ExprId part = value(*s.inner, e);
        const ColumnId all = aggregated(counts ? Function::Sum : e->function, part);
        if (counts && s.keys.empty()) return (of(refer(all, p)).isNull().choose(of(fixed(x_.constant(e->type, 0))), of(refer(all, p)))).id();
        return refer(all, p);
      }
      if (e->function == Function::CountRows) return counted(aggregated(e->function, {}));
      const ColumnId c = aggregated(e->function, value(*s.inner, e->a));
      return counts ? counted(c) : refer(c, p);
    }
    if (!e->aggregates && !isMadeOf(s.keys, e)) {
      if (!(e->uses & ~s.determined)) return refer(aggregated(Function::Any, value(*s.inner, e)), p);
      if (e->kind == Kind::Column) throw SqlError("a value is neither a key of the groups nor an aggregate");
    }
    return fromOperands(e, [&](const Ex* operand) { return value(p, operand); });
  }
  ExprId scalar(const Ex* e) {
    for (const auto& [block, pipe] : finished_)
      if (block == e->block && pipe->scalar) return value(*pipe, block->select[0]);
    Pipe* p = planBlock(*e->block, false);
    if (!(p->sources.size() == 1 && p->sources[0].kind == Source::Kind::Groups && p->sources[0].keys.empty() && p->sources[0].node == p->node)) p = materialize(*p);
    p->scalar = true;
    finished_.push_back({e->block, p});
    return value(*p, e->block->select[0]);
  }

  /// The column of the last node with exactly this value, if it ends a pipeline.
  std::optional<ColumnId> ownColumn(Pipe& p, const Ex* e) {
    if (Source& s = p.sources[0]; s.kind == Source::Kind::Rows && s.node == p.node && p.sources.size() == 1) return plan_.add(plan::Column{s.node, Computed{value(*s.inner, e)}});
    ExprId v = value(p, e);
    if (const auto* u = std::get_if<Unary>(&plan_.exprs[v.index]); u && u->op == UnaryOp::Rescale && !u->amount) v = u->a; // a count
    const auto* column = std::get_if<ColumnRef>(&plan_.exprs[v.index]);
    if (!column || plan_.columns[column->column.index].node != p.node) return std::nullopt;
    return column->column;
  }

  // ---- Operators ------------------------------------------------------------------------------------

  void filter(Pipe& p, std::span<const Ex* const> conditions) {
    std::pmr::vector<ExprId> predicates(arena_);
    for (const Ex* e : conditions) {
      if (e->kind == Kind::Constant && !e->isNull && e->value) continue;
      predicates.push_back(value(p, e));
    }
    if (predicates.empty()) return;
    p.node = plan_.add(Filter{p.node, plan_.list(predicates)});
    if (p.groups.index != UINT32_MAX)
      for (const Ex* e : conditions) p.passed.push_back({&p, e});
  }
  void filter(Pipe& p, ExprId condition) { p.node = plan_.add(Filter{p.node, plan_.list(std::span(&condition, 1))}), p.groups = {UINT32_MAX}; }

  /// Keeps all rows and continues with them.
  Pipe* materialize(Pipe& p) {
    Pipe* next = newPipe();
    next->node = plan_.add(Collect{p.node});
    next->rows = p.rows, next->roots = p.roots, next->grows = p.grows;
    next->sources.push_back({.kind = Source::Kind::Rows, .relations = p.relations(), .node = next->node, .inner = &p});
    return next;
  }

  /// A pipeline of groups as a probe sees it that looks into them.
  Pipe* seenThrough(NodeId probe, const Pipe& groups) {
    Pipe* view = newPipe(groups);
    view->through = probe;
    for (Source& s : view->sources)
      if (s.kind == Source::Kind::Block) s.inner = seenThrough(probe, *s.inner);
    return view;
  }
  /// Whether a value of groups is null if there is no group.
  static bool needsGroup(const Ex* e) {
    if (e->kind == Kind::Aggregate || e->kind == Kind::Column) return true;
    if (e->kind == Kind::Binary) return e->binary < BinaryOp::And && (needsGroup(e->a) || needsGroup(e->b));
    return e->kind == Kind::Unary && e->unary != UnaryOp::IsNull && needsGroup(e->a);
  }
  /// Joins with groups by all of their keys: there is one for each row at most, and it can be found where it is. Returns
  /// false if that is not possible.
  bool lookUp(Pipe& p, Pipe& b, const std::pmr::vector<KeyPair>& pairs, Join join, const Ex* onlyIf) {
    if (b.groups.index == UINT32_MAX || pairs.empty()) return false;
    const NodeId groups = b.groups;
    if (join == Join::Semi && !b.passed.empty()) join = Join::Inner;
    if (join != Join::Inner && !b.passed.empty()) return false;
    if (join == Join::Outer && b.sources[0].kind == Source::Kind::Block && !std::ranges::all_of(b.sources[0].block->select, needsGroup)) return false;
    const auto* joined = std::get_if<GroupJoin>(&plan_.nodes[groups.index]);
    const auto keys = joined ? joined->keys : std::get<Aggregate>(plan_.nodes[groups.index]).keys;
    std::pmr::vector<ExprId> mine(keys.count, ExprId{UINT32_MAX}, arena_);
    std::pmr::vector<KeyPair> found(arena_), rest(arena_);
    for (const KeyPair& k : pairs) { // which of the keys is it?
      uint32_t key = UINT32_MAX;
      const ExprId v = value(b, k.build);
      if (const auto* c = std::get_if<ColumnRef>(&plan_.exprs[v.index])) {
        const plan::Column& column = plan_.columns[c->column.index];
        if (const auto* own = std::get_if<GroupKey>(&column.value); own && column.node == groups) key = own->index;
        if (const auto* entry = std::get_if<FromEntry>(&column.value); entry && joined && column.node == groups) {
          const auto theirs = std::get<HashBuild>(plan_.nodes[std::get<GroupJoin>(plan_.nodes[groups.index]).build.index]).keys;
          const auto* kept = std::get_if<Computed>(&plan_.columns[entry->kept.index].value);
          for (uint32_t i = 0; i < theirs.count && kept; ++i)
            if (plan_.exprLists[theirs.first + i] == kept->value) key = i;
        }
      }
      if (key == UINT32_MAX || mine[key].index != UINT32_MAX || k.probe->type != k.build->type) {
        rest.push_back(k);
      } else {
        mine[key] = value(p, k.probe), found.push_back(k);
      }
    }
    std::erase_if(rest, [&](const KeyPair& k) {
      const uint32_t n = equalAs(k.probe);
      return n && n == equalAs(k.build) && std::ranges::any_of(found, [&](const KeyPair& x) { return equalAs(x.probe) == n && equalAs(x.build) == n; });
    });
    if (std::ranges::contains(mine, ExprId{UINT32_MAX}) || (join != Join::Inner && !rest.empty())) return false;
    if (onlyIf) mine[0] = of(value(p, onlyIf)).choose(of(mine[0]), of(fixed(x_.null(found[0].probe->type)))).id();
    if (join == Join::Inner && isUnique(p, swapped(pairs))) p.roots |= b.roots;
    p.node = plan_.add(HashProbe{p.node, groups, plan_.list(mine), join});
    p.groups = {UINT32_MAX};
    if (join == Join::Inner || join == Join::Outer || join == Join::Mark)
      p.sources.push_back({.kind = Source::Kind::Entry, .relations = b.relations(), .node = p.node, .build = groups, .inner = &b, .optional = join == Join::Outer, .pairs = join == Join::Inner ? keep(found) : std::span<const KeyPair>(), .view = seenThrough(p.node, b)});
    std::pmr::vector<ExprId> conditions(arena_);
    for (const auto& [from, e] : b.passed) conditions.push_back(value(*seenThrough(p.node, *from), e));
    for (const KeyPair& k : rest) conditions.push_back(value(p, x_.binary(BinaryOp::Equal, k.probe, k.build)));
    if (!conditions.empty()) p.node = plan_.add(Filter{p.node, plan_.list(conditions)});
    return true;
  }

  /// The relation whose table a pipeline reads, or read before its rows were kept.
  static uint64_t readBy(const Pipe& p) {
    if (p.sources.empty()) return 0;
    const Source& s = p.sources[0];
    return s.kind == Source::Kind::Table ? s.relations : s.kind == Source::Kind::Rows ? readBy(*s.inner) : 0;
  }
  /// Whether rows that follow each other in the table of this relation have keys that are close to each other.
  bool isInOrder(const Ex* key, uint64_t relation) const {
    if (key->kind != Kind::Column || key->uses != relation || key->column == Ex::kFound) return false;
    const Relation& r = *q_.relations[key->relation];
    return !r.block && q_.tables[r.table].table()->isClustered(key->column);
  }
  /// The share of the rows that have the most common key, as far as it is known. With filters it may be another one.
  double mostCommon(const Ex* key, bool orNull) const {
    while (key->kind == Kind::Translated || key->kind == Kind::Map) key = key->a;
    const ColumnSample* const sample = sampleOf(key);
    return !sample ? 0 : orNull ? std::max(sample->mostCommon, sample->share(sample->nulls)) : sample->mostCommon;
  }
  /// Nanoseconds that workers wait for each other if they add all rows to groups that they share.
  double contention(double rows, double mostCommon) const { return options_.workers > 1 ? rows * mostCommon * kContention : 0; }
  double mostCommon(std::span<const Ex* const> keys, bool orNull) const {
    double all = 1;
    for (const Ex* k : keys) all *= mostCommon(k, orNull);
    return all;
  }
  /// Whether they better look first if there is something to change.
  bool readsFirst(double mostCommon) const { return contention(1, mostCommon) > kToReadFirst; }
  /// A table with the rows of a pipeline, in which `probes` rows of another one look for their keys.
  NodeId addTable(const Pipe& rows, std::span<const ExprId> keys, std::span<const KeyPair> pairs, Duplicates duplicates, const Pipe& prober, double probes, bool hasGroups = false) {
    const NodeId build = plan_.add(HashBuild{rows.node, plan_.list(keys), duplicates});
    double combinations = 1, partners = rows.rows;
    for (const KeyPair& k : pairs) combinations *= valuesOf(k.build), partners *= equality(k.probe, k.build);
    const bool single = pairs.size() == 1;
    double common = hasGroups, filled = duplicates == Duplicates::Drop;
    for (const KeyPair& k : pairs) {
      if (hasGroups) common *= mostCommon(k.probe, false);
      if (filled > 0) filled *= mostCommon(k.build, false);
    }
    tables_.push_back({build, {.rows = std::max(rows.rows, 1.0), .combinations = combinations, .bytes = hasGroups ? 16.0 : 0.0, .probes = probes, .found = probes * std::min(partners, 1.0),
                               .filledInOrder = single && isInOrder(pairs[0].build, readBy(rows)), .probedInOrder = single && isInOrder(pairs[0].probe, readBy(prober)), .mostCommon = common, .mostFilled = filled}, pairs.empty() ? 0 : pairs[0].build->uses});
    return build;
  }
  /// A column that the entries of a table keep.
  ColumnId keep(NodeId build, ExprId v, const Ex* e) {
    const size_t before = plan_.columns.size();
    const ColumnId c = plan_.add(plan::Column{build, Computed{v}});
    if (plan_.columns.size() != before)
      if (const auto t = std::ranges::find(tables_, build, &Table::build); t != tables_.end()) t->size.bytes += bytesOf(e);
    return c;
  }
  static double bytesOf(const Ex* e) {
    if (e->type.kind == TypeKind::Text) return 4;
    const double values = static_cast<double>(e->hi) - static_cast<double>(e->lo) + 2;
    return isDouble(e) || values > 0x1p32 ? 8 : values > 0x1p16 ? 4 : values > 0x1p8 ? 2 : 1;
  }

  /// How many values its range has.
  static double valuesOf(const Ex* e) { return static_cast<double>(e->hi) - static_cast<double>(e->lo) + 1; }

  /// What is known about a table before it is there.
  struct TableSize {
    double rows, combinations; // of its keys
    double bytes;              // of what an entry keeps
    double probes, found;      // how many of them have a partner
    bool filledInOrder = false, probedInOrder = false; // by key, more or less
    double mostCommon = 0;     // share of the probes with the most common key, if they add to groups
    double mostFilled = 0;     // share of the rows with the most common key, if only one of them stays
    double direct() const { return combinations * std::max(bytes, 1.0); }
    double buckets() const { return std::exp2(std::ceil(std::log2(std::max(rows, 1.0))) + 1) * 8; }
    double entries() const { return rows * (16 + bytes); }
  };
  /// Nanoseconds to get something out of that many bytes while the processor is busy with other rows, too.
  static double access(double bytes) {
    const double size = std::log2(std::max(bytes, 1.0));
    return size < 17 ? .4 : size < 23 ? .4 + (size - 17) * .12 : std::min(1.1 + (size - 23) * .8, 5.0);
  }
  /// Nanoseconds of one worker to fill a table and to look for all keys in it, more or less.
  static double costOfDirect(const TableSize& t) {
    const double random = access(t.direct()), next = std::min(random, .5);
    return t.direct() * .1 + t.rows * (1 + (t.filledInOrder ? next : random)) + t.probes * (.5 + (t.probedInOrder ? next : random));
  }
  static double costOfHashed(const TableSize& t, bool keeps = false) {
    return t.rows * (5 + access(t.buckets()) + access(t.entries())) + t.probes * (1 + access(t.buckets())) + t.found * ((keeps ? 2 : 1) + access(t.entries()));
  }
  bool canBeDirect(const TableSize& t) const {
    return options_.direct != Use::Never && t.combinations <= 0x1p31 && t.direct() <= static_cast<double>(memoryLimit()) / 8;
  }
  bool isBetterDirect(const TableSize& t) const {
    return canBeDirect(t) && (options_.direct == Use::IfPossible || costOfDirect(t) <= costOfHashed(t));
  }

  /// With what the processor loses where it cannot predict whether a key is there.
  double costOf(const TableSize& t, bool unique) const {
    const double share = std::min(t.found / std::max(t.probes, 1.0), 1.0); // if a key has several partners on average, most have one
    return t.probes * std::min(share, 1 - share) * kMisprediction + (unique && isBetterDirect(t) ? costOfDirect(t) : costOfHashed(t, !unique));
  }

  /// The same for groups in a hash table, for which all these rows look.
  static double costOfGroups(double rows, double groups) { return rows * (groups < kManyGroups ? 4 : 12); }

  /// Decides for each table between an entry for every possible key and a hash table, when all is known that it keeps.
  void placeTables() {
    for (const Table& t : tables_) {
      auto& build = std::get<HashBuild>(plan_.nodes[t.build.index]);
      if (readsFirst(t.size.mostCommon))
        for (plan::Node& n : plan_.nodes)
          if (auto* join = std::get_if<GroupJoin>(&n); join && join->build == t.build) join->readFirst = true;
      if (build.duplicates == Duplicates::Keep || !canBeDirect(t.size)) continue;
      const bool places = isBetterDirect(t.size);
      if (places) build.placement = Placement::Direct;
      if (places) build.readFirst = readsFirst(t.size.mostFilled);
      if (places) placeSums(t.build, t.size);
      if (options_.notes) {
        const auto r = t.relations ? q_.relations[static_cast<size_t>(std::countr_zero(t.relations))] : nullptr;
        note("table of {}: {}, about {:.0f} rows for {:.0f} keys and {:.0f} probes; direct {:.0f} KB and {:.0f} us, hashed {:.0f} KB and {:.0f} us", r ? nameOf(*r) : "one key", places ? "direct" : "hashed", t.size.rows, t.size.combinations, t.size.probes, t.size.direct() / 1024, costOfDirect(t.size) / 1e3, (t.size.buckets() + t.size.entries()) / 1024, costOfHashed(t.size) / 1e3);
      }
    }
  }

  /// Decides whether workers that aggregate into the entries of a direct table have sums of their own.
  void placeSums(NodeId build, const TableSize& t) {
    const double arrays = t.combinations * 8 * 4 * std::max(options_.workers, 1u); // bytes, if there are as many as possible
    if (options_.own == Use::Never || arrays > static_cast<double>(memoryLimit()) / 8) return;
    if (options_.own != Use::IfPossible && t.found < t.combinations * kRowsToAddUp && contention(t.found, t.mostCommon) < arrays / 4 * kToAddUp) return;
    for (plan::Node& n : plan_.nodes)
      if (auto* join = std::get_if<GroupJoin>(&n); join && join->build == build) join->own = true;
  }

  List<ExprId> valuesOf(Pipe& p, std::span<const Ex* const> all) {
    std::pmr::vector<ExprId> ids(arena_);
    for (const Ex* e : all) ids.push_back(value(p, e));
    return plan_.list(ids);
  }

  /// Takes as many pairs as fit a key. The others stay in `pairs` behind them, and it returns how many it took.
  /// Columns with the same number are equal in all rows where their relations are joined. 0 is for all others.
  uint32_t equalAs(const Ex* e) const {
    const auto at = std::ranges::find(equal_, e, &std::pair<const Ex*, uint32_t>::first);
    return at == equal_.end() ? 0 : at->second;
  }
  /// Takes out the pairs that follow from those before them.
  std::pmr::vector<KeyPair> takeImplied(std::pmr::vector<KeyPair>& pairs) {
    std::pmr::vector<KeyPair> implied(arena_);
    for (size_t i = 1; i < pairs.size() && !equal_.empty();) {
      const uint32_t n = equalAs(pairs[i].probe);
      if (n && n == equalAs(pairs[i].build) && std::ranges::any_of(pairs.begin(), pairs.begin() + static_cast<std::ptrdiff_t>(i), [&](const KeyPair& k) { return equalAs(k.probe) == n && equalAs(k.build) == n; }))
        implied.push_back(pairs[i]), pairs.erase(pairs.begin() + static_cast<std::ptrdiff_t>(i));
      else
        ++i;
    }
    return implied;
  }
  /// Adds the equalities between columns that follow from others, so that any two of the relations can be joined first.
  void deriveEqualities(Exs& where) {
    std::pmr::vector<Exs> sets(arena_);
    for (const Ex* e : where) {
      if (!isEquality(e) || e->a->kind != Kind::Column || e->b->kind != Kind::Column || e->a->type != e->b->type || !canBeKey(e->a) || e->a->uses == e->b->uses) continue;
      const auto setOf = [&](const Ex* c) { return std::ranges::find_if(sets, [&](const Exs& s) { return std::ranges::contains(s, c); }); };
      auto a = setOf(e->a), b = setOf(e->b);
      if (a == sets.end() && b == sets.end()) {
        sets.push_back(Exs({e->a, e->b}, arena_));
      } else if (a == sets.end()) {
        b->push_back(e->a);
      } else if (b == sets.end()) {
        a->push_back(e->b);
      } else if (a != b) {
        a->insert(a->end(), b->begin(), b->end());
        sets.erase(b);
      }
    }
    for (const Exs& set : sets) {
      uint64_t uses = 0;
      for (const Ex* c : set) uses |= c->uses;
      if (set.size() < 3 || set.size() > 8 || static_cast<size_t>(std::popcount(uses)) < set.size()) continue;
      const auto number = static_cast<uint32_t>(equal_.empty() ? 1 : equal_.back().second + 1);
      if (number > 63) return;
      for (const Ex* c : set) equal_.push_back({c, number});
      for (size_t i = 0; i < set.size(); ++i)
        for (size_t k = 0; k < i; ++k)
          if (std::ranges::none_of(where, [&](const Ex* e) { return isEquality(e) && ((e->a == set[i] && e->b == set[k]) || (e->a == set[k] && e->b == set[i])); }))
            where.push_back(x_.binary(BinaryOp::Equal, set[k], set[i]));
    }
  }

  size_t choosePairs(std::pmr::vector<KeyPair>& pairs) {
    size_t n = 0;
    unsigned __int128 width = 1;
    for (size_t i = 0; i < pairs.size(); ++i) {
      if (!canBeKey(pairs[i].probe)) continue;
      const unsigned __int128 w = widthOf(pairs[i].probe, pairs[i].build);
      if (n && (w >> 62 || (width * w) >> 62)) continue;
      width = w >> 62 ? static_cast<unsigned __int128>(1) << 62 : width * w;
      std::swap(pairs[i], pairs[n++]);
    }
    return n;
  }

  /// Joins with the rows of another pipeline. `pairs` is empty for all combinations.
  void probe(Pipe& p, Pipe* b, std::pmr::vector<KeyPair> pairs, Join join, bool single = false, const Ex* onlyIf = nullptr) {
    const bool passesOn = join == Join::Inner || join == Join::Outer;
    if (options_.lookUpGroups && lookUp(p, *b, pairs, join, onlyIf)) return;
    p.groups = {UINT32_MAX};
    std::pmr::vector<KeyPair> rest(arena_), known = join == Join::Inner ? takeImplied(pairs) : std::pmr::vector<KeyPair>(arena_);
    const size_t n = choosePairs(pairs);
    if (!pairs.empty() && n < pairs.size()) {
      if (join != Join::Inner && n < pairs.size()) throw SqlError("the keys of a join are not supported");
      rest.assign(pairs.begin() + static_cast<std::ptrdiff_t>(n), pairs.end());
      pairs.erase(pairs.begin() + static_cast<std::ptrdiff_t>(n), pairs.end());
    }
    std::erase_if(known, [&](const KeyPair& k) { return std::ranges::none_of(pairs, [&](const KeyPair& x) { return equalAs(x.probe) == equalAs(k.probe); }); });
    known.insert(known.begin(), pairs.begin(), pairs.end()); // all that is equal if the keys are
    const bool unique = single || isUnique(*b, known);
    const uint64_t both = (unique ? p.roots : 0) | (join == Join::Inner && isUnique(p, swapped(known)) ? b->roots : 0);
    if (b->multiplies) b = materialize(*b);
    std::pmr::vector<ExprId> mine(arena_), theirs(arena_);
    for (const KeyPair& k : pairs) mine.push_back(value(p, k.probe)), theirs.push_back(value(*b, k.build));
    if (pairs.empty()) mine.push_back(fixed(x_.constant(typeOf<Dec<0>>(), 0))), theirs.push_back(mine[0]);
    if (onlyIf) mine[0] = of(value(p, onlyIf)).choose(of(mine[0]), of(fixed(x_.null(pairs.empty() ? typeOf<Dec<0>>() : pairs[0].probe->type)))).id();
    const NodeId build = addTable(*b, theirs, pairs, unique ? Duplicates::Refuse : passesOn ? Duplicates::Keep : Duplicates::Drop, p, p.rows);
    p.node = plan_.add(HashProbe{p.node, build, plan_.list(mine), join});
    if (passesOn || join == Join::Mark)
      p.sources.push_back({.kind = Source::Kind::Entry, .relations = b->relations(), .node = p.node, .build = build, .inner = b, .optional = join == Join::Outer, .pairs = join == Join::Inner ? keep(known) : std::span<const KeyPair>()});
    if (passesOn) p.multiplies |= !unique, p.grows |= !unique || b->grows, p.roots = both;
    for (const KeyPair& k : rest) filter(p, std::array{x_.binary(BinaryOp::Equal, k.probe, k.build)});
  }

  // ---- What can be known ----------------------------------------------------------------------------

  /// Whether each row of the pipeline has other values for these keys.
  bool isUnique(const Pipe& b, std::span<const KeyPair> pairs) {
    bool unique = false;
    for (uint64_t roots = b.roots; roots && !unique; roots &= roots - 1)
      q_.forEachUnique(*q_.relations[static_cast<size_t>(std::countr_zero(roots))], [&](std::span<const Ex* const> columns) {
        unique |= std::ranges::all_of(columns, [&](const Ex* c) { return std::ranges::any_of(pairs, [&](const KeyPair& k) { return k.build == c; }); });
      });
    return unique;
  }

  // ---- Estimates ------------------------------------------------------------------------------------

  /// How many values there are, for rows before any filter.
  double distinct(const Ex* e) {
    double n = 1e18;
    if (e->type.kind != TypeKind::Double && e->type.kind != TypeKind::Text) n = static_cast<double>(e->hi) - static_cast<double>(e->lo) + 1;
    if (e->kind == Kind::Column && e->column != Ex::kFound) {
      const Relation& r = *q_.relations[e->relation];
      if (!r.block) n = std::min(n, static_cast<double>(q_.tables[r.table].table()->distinct(e->column)));
      else n = std::min(n, std::max(1.0, rowsOf(r)));
    }
    return std::max(n, 1.0);
  }
  double rowsOf(const Relation& r) const { return r.block ? estimated_[r.id] : static_cast<double>(q_.tables[r.table].table()->rows()); }

  /// How many there are in both columns together, if the values of one are also in the other.
  double distinct(const Ex* a, const Ex* b) {
    if (isUniqueColumn(a)) return distinct(a); // and the other one can have gaps that it knows nothing about
    if (isUniqueColumn(b)) return distinct(b);
    return std::max(distinct(a), distinct(b));
  }
  /// The share of the rows that have a value, as the key of a join needs one. If the query has a condition for it, that
  /// counts the nulls already.
  double notNull(const Ex* e) const {
    while (e->a && (e->kind == Kind::Translated || e->kind == Kind::Map || (e->kind == Kind::Unary && e->unary != UnaryOp::IsNull))) e = e->a;
    const ColumnSample* const sample = e->nullable ? sampleOf(e) : nullptr;
    if (!sample || !sample->nulls) return 1;
    for (const Ex* x : q_.expressions.all())
      if ((x->kind == Kind::Unary && x->unary == UnaryOp::IsNull && x->a == e) || (x->kind == Kind::Map && x->a == e && x->type.kind == TypeKind::Bool) || (x->kind == Kind::Binary && x->binary >= BinaryOp::Less && ((x->a == e && isFixed(x->b)) || (x->b == e && isFixed(x->a))))) return 1;
    return std::max(1 - sample->share(sample->nulls), 1e-3);
  }
  /// How many of all pairs of rows have the same value in both columns.
  double equality(const Ex* a, const Ex* b) { return notNull(a) * notNull(b) / distinct(a, b); }
  bool isUniqueColumn(const Ex* e) const {
    if (e->kind != Kind::Column || e->column == Ex::kFound) return false;
    const Relation& r = *q_.relations[e->relation];
    return !r.block && q_.tables[r.table].table()->schema().columns[e->column].unique;
  }
  const ColumnSample* sampleOf(const Ex* e) const { return q_.sampleOf(e).get(); }
  /// The value of a constant or of a parameter, as far as it is known.
  std::optional<int64_t> valueOf(const Ex* fixed) const {
    if (fixed->kind == Kind::Constant) return fixed->isNull ? std::nullopt : std::optional(fixed->value);
    if (q_.expected.empty() || q_.expected[fixed->column].null) return std::nullopt;
    return q_.expected[fixed->column].value;
  }
  double selectivityOfEqual(const Ex* a, const Ex* b) {
    const double usual = 1 / distinct(a, b);
    if (isDouble(a) || (!isFixed(a) && !isFixed(b))) return usual;
    const ColumnSample* const sample = sampleOf(isFixed(a) ? b : a);
    const auto value = valueOf(isFixed(a) ? a : b);
    return sample && value ? sample->share(sample->below(*value, true) - sample->below(*value, false), usual) : usual;
  }

  double selectivity(const Ex* e) {
    switch (e->kind) {
    case Kind::Constant: return e->isNull || !e->value ? 0 : 1;
    case Kind::Unary:
      if (e->unary == UnaryOp::Not) return 1 - selectivity(e->a);
      if (e->unary != UnaryOp::IsNull) return .3;
      if (const ColumnSample* const sample = sampleOf(e->a); sample && q_.relations[e->a->relation]->join != Join::Outer) return sample->share(sample->nulls);
      return .05; // for example because there is no partner
    case Kind::Map: {
      size_t ones = 0;
      if (const ColumnSample* const sample = sampleOf(e->a); sample && sample->values.size() >= 64) { // some of them are enough
        size_t n = 0;
        for (size_t i = 0; i < sample->values.size(); i += 4, ++n)
          if (const __int128 at = __int128{sample->base} + sample->values[i] - e->value; i >= sample->nulls && at >= 0 && at < static_cast<__int128>(e->bytes.size())) ones += e->bytes[static_cast<size_t>(at)] != 0;
        return std::max(static_cast<double>(ones), .5) / static_cast<double>(n);
      }
      for (uint8_t b : e->bytes) ones += b != 0;
      return static_cast<double>(ones) / static_cast<double>(e->bytes.size());
    }
    case Kind::Test: return e->pattern->test == TextFilter::Test::Like ? .05 : .3;
    case Kind::Binary: break;
    default: return .3;
    }
    const Ex *a = e->a, *b = e->b;
    switch (e->binary) {
    case BinaryOp::And: return selectivity(a) * selectivity(b);
    case BinaryOp::Or: return 1 - (1 - selectivity(a)) * (1 - selectivity(b));
    case BinaryOp::Equal: return selectivityOfEqual(a, b);
    case BinaryOp::NotEqual: return 1 - selectivityOfEqual(a, b);
    default: break;
    }
    if (isDouble(a) || (!isFixed(a) && !isFixed(b))) return .4;
    const Ex *k = isFixed(a) ? a : b, *v = k == a ? b : a;
    int64_t bound = k->value;
    if (k->kind == Kind::Parameter) {
      if (q_.expected.empty()) return kUnknownBound;
      if (q_.expected[k->column].null) return 0;
      bound = q_.expected[k->column].value;
    }
    if (v->kind == Kind::Aggregate && v->function != Function::Min && v->function != Function::Max && v->function != Function::Average && (!v->a || v->a->lo >= 0)) {
      // A sum has no largest value that would say something, but what it is on average.
      const double one = v->function == Function::Sum ? (static_cast<double>(v->a->lo) + static_cast<double>(v->a->hi)) / 2 : 1;
      const double above = std::exp(-static_cast<double>(bound) / std::max(one * perGroup_, 1.0));
      return std::clamp(k == b ? 1 - above : above, 0.0, 1.0);
    }
    const double width = static_cast<double>(v->hi) - static_cast<double>(v->lo) + 1;
    double below = (static_cast<double>(bound) - static_cast<double>(v->lo) + ((e->binary == BinaryOp::LessEqual) == (k == b))) / width;
    below = std::clamp(below, 0.0, 1.0);
    const double passes = k == b ? below : 1 - below;
    const ColumnSample* const sample = sampleOf(v);
    if (!sample) return passes;
    const size_t less = sample->below(bound, (e->binary == BinaryOp::LessEqual) == (k == b)), n = k == b ? less : sample->count() - less;
    return sample->share(n, passes * (1 - sample->share(sample->nulls)));
  }
  /// Of all these at once. Two bounds of one value are an interval.
  double selectivity(std::span<const Ex* const> conditions, double perGroup) {
    perGroup_ = std::max(perGroup, 1.0);
    return selectivity(conditions);
  }
  double selectivity(std::span<const Ex* const> conditions) {
    double all = 1;
    for (size_t i = 0; i < conditions.size(); ++i) {
      const Ex* e = conditions[i];
      const double s = selectivity(e);
      bool paired = false;
      if (const Ex* v = boundedBy(e))
        for (size_t j = 0; j < i && !paired; ++j)
          if (boundedBy(conditions[j]) == v && (conditions[j]->a == v) != (e->a == v)) {
            const double other = selectivity(conditions[j]);
            const ColumnSample* const sample = sampleOf(v);
            const bool unknown = q_.expected.empty() && (hasParameter(e) || hasParameter(conditions[j]));
            if (other > 0) all = all / other * (unknown ? kUnknownInterval : std::max(s + other - 1 + (sample ? sample->share(sample->nulls) : 0), 1 / std::max(distinct(v), 1e3))), paired = true;
          }
      if (!paired) all *= s;
    }
    return std::max(all, 1e-9);
  }
  static const Ex* boundedBy(const Ex* e) {
    if (e->kind != Kind::Binary || (e->binary != BinaryOp::Less && e->binary != BinaryOp::LessEqual)) return nullptr;
    return isFixed(e->b) ? e->a : isFixed(e->a) ? e->b : nullptr;
  }
  static bool isFixed(const Ex* e) { return e->kind == Kind::Constant || e->kind == Kind::Parameter; }
  static bool hasParameter(const Ex* comparison) { return comparison->a->kind == Kind::Parameter || comparison->b->kind == Kind::Parameter; }
  // How many rows pass a comparison with a parameter that can be anything, and how many two of them for one value.
  static constexpr double kUnknownBound = .3, kUnknownInterval = .1;
  double groupsOf(std::span<const Ex* const> keys, double rows) {
    double n = 1;
    for (const Ex* k : keys) n = std::min(n * distinct(k), 1e18);
    return std::max(1.0, std::min(n, rows));
  }

  // ---- The order of joins ---------------------------------------------------------------------------

  struct Tree {
    uint64_t set = 0; // of relations
    double rows = 0, cost = 0;
    const Tree *probe = nullptr, *build = nullptr;
    uint64_t roots = 0; // the relations of which no row comes twice
    bool multiplies = false;
  };
  struct Edge {
    const Ex* condition;
    const Ex *a, *b;
    uint32_t ra, rb; // positions in `inner`
    uint32_t equal;  // see equal_
  };
  /// What is known about a block while it is planned.
  struct Joins {
    explicit Joins(std::pmr::memory_resource* arena) : inner(arena), others(arena), leaves(arena), edges(arena), rest(arena), uniques(arena) {}
    Block* block = nullptr;
    std::pmr::vector<Relation*> inner, others;
    std::pmr::vector<Pipe*> leaves; // of `inner`, and what was joined with them
    std::pmr::vector<Edge> edges;
    Exs rest;                       // conditions that are not applied yet
    std::array<uint32_t, 64> neighbors{}; // as positions
    struct Unique {
      uint32_t relation;
      std::array<uint32_t, 4> partners; // who is compared with each of its columns
      uint32_t count;
    };
    std::pmr::vector<Unique> uniques;
    uint32_t of(uint64_t relations) const { // as positions
      uint32_t set = 0;
      for (uint32_t i = 0; i < leaves.size(); ++i) set |= uint32_t{(relations & leaves[i]->relations()) != 0} << i;
      return set;
    }
  };

  const Tree* leafTree(const Joins& j, uint32_t i) {
    Tree t{.set = uint64_t{1} << i, .rows = j.leaves[i]->rows, .roots = uint64_t{1} << i, .multiplies = j.leaves[i]->multiplies};
    return newTree(t);
  }
  const Tree* newTree(const Tree& t) { return new (arena_->allocate(sizeof(Tree), alignof(Tree))) Tree(t); }

  /// How many of all combinations of two relations fit together. Columns in `counted` are known to be equal already.
  double matching(const Joins& j, uint32_t x, uint32_t y, uint64_t& counted) {
    double all = 1;
    bool isKnown = false;
    const uint64_t before = counted;
    for (const Edge& e : j.edges) {
      if (!((e.ra == x && e.rb == y) || (e.ra == y && e.rb == x))) continue;
      const uint64_t bit = e.equal ? uint64_t{1} << (e.equal & 63) : 0;
      if (before & bit) isKnown = true;
      else all *= equality(e.a, e.b), counted |= bit;
    }
    if (isKnown) return all;
    // Keys of several columns are not independent.
    for (const auto& u : j.uniques) {
      if (u.relation != x && u.relation != y) continue;
      const uint32_t other = u.relation == x ? y : x;
      bool covered = true;
      for (uint32_t i = 0; i < u.count; ++i) covered &= u.partners[i] >> other & 1;
      if (covered && u.count > 1) all = std::max(all, 1 / std::max(1.0, rowsOf(*j.inner[u.relation])));
    }
    return all;
  }
  bool isUnique(const Joins& j, const Tree& build, uint64_t probe) const {
    return std::ranges::any_of(j.uniques, [&](const Joins::Unique& u) {
      if (!(build.roots >> u.relation & 1)) return false;
      for (uint32_t i = 0; i < u.count; ++i)
        if (!(u.partners[i] & probe)) return false;
      return true;
    });
  }
  /// The position of the relation that the pipeline reads.
  static uint32_t readBy(const Tree& t) { return t.probe ? readBy(*t.probe) : static_cast<uint32_t>(std::countr_zero(t.set)); }
  Tree join(const Joins& j, const Tree& p, const Tree& b, double rows) const {
    Tree t{.set = p.set | b.set, .rows = rows, .probe = &p, .build = &b, .multiplies = p.multiplies};
    const bool unique = isUnique(j, b, p.set);
    t.roots = (unique ? p.roots : 0) | (isUnique(j, p, b.set) ? b.roots : 0);
    t.multiplies |= !unique;
    TableSize size{.rows = std::max(b.rows, 1.0), .combinations = 1, .bytes = 4, .probes = p.rows, .found = unique ? std::min(rows, p.rows) : rows};
    uint64_t counted = 0;
    uint32_t keys = 0;
    for (const Edge& e : j.edges) {
      const bool there = p.set >> e.ra & b.set >> e.rb & 1, back = p.set >> e.rb & b.set >> e.ra & 1;
      if (!(there || back) || (e.equal && counted >> e.equal & 1)) continue;
      size.combinations *= valuesOf(there ? e.b : e.a);
      const Ex *probed = there ? e.a : e.b, *built = there ? e.b : e.a;
      size.probedInOrder = isInOrder(probed, j.inner[readBy(p)]->bit()), size.filledInOrder = isInOrder(built, j.inner[readBy(b)]->bit());
      ++keys;
      if (e.equal) counted |= uint64_t{1} << e.equal;
    }
    if (keys > 1) size.probedInOrder = size.filledInOrder = false;
    t.cost = p.cost + b.cost + rows + costOf(size, unique);
    if (b.multiplies) t.cost += b.rows * 6;
    return t;
  }

  double joinedRows(const Joins& j, const Tree& x, const Tree& y) {
    double rows = x.rows * y.rows;
    struct Pair {
      uint32_t x, y;
      double matching;
    };
    std::array<Pair, 32> pairs;
    size_t n = 0;
    const auto find = [&](auto&& f) {
      for (uint64_t s = x.set; s; s &= s - 1) {
        const auto i = static_cast<uint32_t>(std::countr_zero(s));
        for (uint64_t t = j.neighbors[i] & y.set; t; t &= t - 1) {
          const auto k = static_cast<uint32_t>(std::countr_zero(t));
          uint64_t counted = 0;
          f(Pair{i, k, matching(j, i, k, counted)});
        }
      }
    };
    if (equal_.empty()) {
      find([&](const Pair& p) { rows *= p.matching; });
    } else { // those who say the most come first, and the others only say what is new
      find([&](const Pair& p) { n < pairs.size() ? void(pairs[n++] = p) : void(); });
      std::ranges::sort(pairs.begin(), pairs.begin() + n, {}, &Pair::matching);
      uint64_t counted = 0;
      for (const Pair& p : std::span(pairs.data(), n)) rows *= matching(j, p.x, p.y, counted);
    }
    return std::max(rows, 1e-3);
  }

  /// All ways to put connected sets of relations together (Moerkotte and Neumann, "Analysis of Two Existing and One New
  /// Dynamic Programming Algorithm for the Generation of Optimal Bushy Join Trees without Cross Products").
  class Search {
  public:
    Search(Planner& planner, const Joins& j) : planner_(planner), j_(j), n_(static_cast<uint32_t>(j.inner.size())), best_(planner.arena_) {}
    /// How many pairs of sets there are to join, or one more than `most` if there are more than that.
    uint32_t pairs(uint32_t most) {
      most_ = most, pairs_ = 0;
      forEachPair();
      return pairs_;
    }
    const Tree* run() {
      most_ = UINT32_MAX, pairs_ = 0;
      best_.assign(size_t{1} << n_, nullptr);
      for (uint32_t i = 0; i < n_; ++i) best_[1u << i] = planner_.leafTree(j_, i);
      forEachPair();
      return best_.back();
    }

    const Tree* withGroups(const Exs& keys) {
      const auto all = static_cast<uint32_t>(best_.size() - 1);
      return planner_.withGroups(j_, *best_.back(), keys, [&](auto&& f) {
        for (uint32_t b = 1; b < all; ++b) f(best_[all ^ b], best_[b]);
      });
    }

  private:
    uint32_t neighbors(uint32_t set) const {
      uint32_t all = 0;
      for (uint32_t s = set; s; s &= s - 1) all |= j_.neighbors[static_cast<size_t>(std::countr_zero(s))];
      return all & ~set;
    }
    /// Those with larger parts come later. Ends early if there are too many.
    void forEachPair() {
      for (uint32_t i = n_; i-- > 0 && pairs_ <= most_;) {
        const uint32_t one = 1u << i;
        complements(one);
        grow(one, (one << 1) - 1);
      }
    }
    void grow(uint32_t set, uint32_t excluded) {
      const uint32_t near = neighbors(set) & ~excluded;
      for (uint32_t s = near & -near; s && pairs_ <= most_; s = (s - near) & near) complements(set | s);
      for (uint32_t s = near & -near; s && pairs_ <= most_; s = (s - near) & near) grow(set | s, excluded | near);
    }
    void complements(uint32_t set) {
      const uint32_t excluded = set | ((set & -set) * 2 - 1);
      const uint32_t near = neighbors(set) & ~excluded;
      for (uint32_t s = near; s && pairs_ <= most_;) {
        const uint32_t v = std::bit_floor(s);
        s ^= v;
        consider(set, v);
        growComplement(set, v, excluded | (near & (v * 2 - 1)));
      }
    }
    void growComplement(uint32_t set, uint32_t other, uint32_t excluded) {
      const uint32_t near = neighbors(other) & ~excluded;
      for (uint32_t s = near & -near; s && pairs_ <= most_; s = (s - near) & near) consider(set, other | s);
      for (uint32_t s = near & -near; s && pairs_ <= most_; s = (s - near) & near) growComplement(set, other | s, excluded | near);
    }
    void consider(uint32_t a, uint32_t b) {
      ++pairs_;
      if (!best_.empty()) planner_.consider(j_, *best_[a], *best_[b], best_[a | b]);
    }
    Planner& planner_;
    const Joins& j_;
    const uint32_t n_;
    uint32_t most_ = 0, pairs_ = 0;
    std::pmr::vector<const Tree*> best_; // for each set, and empty as long as they are only counted
  };
  /// The fastest order among those that end with a join whose table can have the groups, if that is better than the fastest of
  /// all and a hash table for them. `forEach` calls its argument with the two sides of the last join.
  const Tree* withGroups(const Joins& j, const Tree& fastest, const Exs& keys, auto&& forEach) {
    const Tree* found = &fastest;
    double cost = options_.orderToFuse == Use::IfPossible ? 1e300 : fastest.cost + costOfGroups(fastest.rows, groupsOf(keys, fastest.rows));
    forEach([&](const Tree* probe, const Tree* build) { // all of these are connected with each other, as all relations are
      if (!build || !probe) return;
      const Tree t = join(j, *probe, *build, fastest.rows);
      const double other = t.cost + build->rows * kToReadEntry;
      if (other < cost && fusible(j, t, keys) == &t) cost = other, found = newTree(t);
    });
    return found;
  }
  void consider(const Joins& j, const Tree& x, const Tree& y, const Tree*& best) {
    const double rows = best ? best->rows : joinedRows(j, x, y);
    for (const Tree& t : {join(j, x, y, rows), join(j, y, x, rows)})
      if (!best || t.cost < best->cost) best = newTree(t);
  }

  /// An order for more relations than `Search` can try. It puts them in a line, and then finds the best way to join neighbors
  /// (Neumann and Radke, "Adaptive Optimization of Very Large Join Queries"). There are at most n^3 / 6 pairs of these, and if
  /// that is too much, one side has few relations.
  /// The line comes from joining the pair that looks best until one is left, in two ways. As that only joins neighbors, too, the
  /// result is never slower.
  class Line {
  public:
    Line(Planner& planner, const Joins& j) : planner_(planner), j_(j), n_(static_cast<uint32_t>(j.inner.size())), best_(size_t{n_} * n_, nullptr, planner.arena_) {}
    const Tree* run() {
      // The fewest rows are best for most queries, but now and then something cheap in between is much better.
      const Part byRows = joinGreedily([](const Tree& t) { return t.rows; });
      const Part bySavings = joinGreedily([](const Tree& t) { return (t.rows - t.probe->rows) / (t.cost - t.probe->cost - t.build->cost); });
      const Part& better = byRows.tree->cost <= bySavings.tree->cost ? byRows : bySavings;
      place(better, *better.tree, 0);
      const uint32_t smaller = mostInSmaller();
      for (uint32_t size = 2; size <= n_; ++size)
        for (uint32_t first = 0; first + size <= n_; ++first)
          for (uint32_t k = 1; k < size; ++k) {
            if (std::min(k, size - k) > smaller) continue;
            const Tree *x = at(first, k), *y = at(first + k, size - k);
            if (x && y && near(*x) & y->set) ++pairs_, planner_.consider(j_, *x, *y, at(first, size));
          }
      return at(0, n_);
    }
    /// See there. This only knows the orders that divide the line at one place.
    const Tree* withGroups(const Exs& keys) {
      return planner_.withGroups(j_, *at(0, n_), keys, [&](auto&& f) {
        for (uint32_t k = 1; k < n_; ++k) f(at(0, k), at(k, n_ - k)), f(at(k, n_ - k), at(0, k));
      });
    }
    uint32_t pairs() const { return pairs_; }

  private:
    struct Part {
      const Tree* tree;
      uint32_t near;                    // the relations next to it
      std::array<uint8_t, 32> relations; // as they will be in the line
      uint32_t count;
    };
    /// How many relations the smaller side of a join can have so that there are not too many pairs. It is at least one.
    uint32_t mostInSmaller() const {
      for (uint32_t most = 1;; ++most) {
        uint32_t pairs = 0;
        for (uint32_t size = 2; size <= n_; ++size) pairs += (n_ - size + 1) * std::min(size - 1, 2 * (most + 1));
        if (pairs > planner_.options_.mostPairs || most >= n_ / 2) return most;
      }
    }
    const Tree*& at(uint32_t first, uint32_t size) { return best_[size_t{first} * n_ + size - 1]; }
    uint32_t near(const Tree& t) const {
      uint32_t all = 0;
      for (uint64_t s = t.set; s; s &= s - 1) all |= j_.neighbors[static_cast<size_t>(std::countr_zero(s))];
      return all;
    }
    /// Joins the pair with the smallest rank again and again.
    Part joinGreedily(auto&& rank) {
      std::pmr::vector<Part> parts(planner_.arena_);
      for (uint32_t i = 0; i < n_; ++i) parts.push_back({.tree = planner_.leafTree(j_, i), .near = j_.neighbors[i], .relations = {static_cast<uint8_t>(i)}, .count = 1});
      struct Pair {
        const Tree* tree = nullptr;
        double rank = 0;
      };
      std::pmr::vector<Pair> pairs(size_t{n_} * n_, planner_.arena_); // of parts, the first one with the smaller position
      const auto look = [&](uint32_t a, uint32_t b) {
        const Tree &x = *parts[a].tree, &y = *parts[b].tree;
        Pair& p = pairs[size_t{a} * n_ + b];
        p.tree = nullptr;
        if (!(parts[a].near & y.set)) return;
        planner_.consider(j_, x, y, p.tree);
        ++pairs_;
        p.rank = rank(*p.tree);
      };
      for (uint32_t a = 0; a < n_; ++a)
        for (uint32_t b = a + 1; b < n_; ++b) look(a, b);
      for (uint32_t left = n_; left > 1; --left) {
        uint32_t x = 0, y = 0;
        for (uint32_t a = 0; a < n_; ++a)
          for (uint32_t b = a + 1; b < n_; ++b)
            if (pairs[size_t{a} * n_ + b].tree && (!y || pairs[size_t{a} * n_ + b].rank < pairs[size_t{x} * n_ + y].rank)) x = a, y = b;
        Part &to = parts[x], &from = parts[y];
        to.tree = pairs[size_t{x} * n_ + y].tree;
        connect(to, from);
        for (uint32_t i = 0; i < n_; ++i) {
          pairs[size_t{std::min(i, y)} * n_ + std::max(i, y)].tree = nullptr;
          if (i != x && parts[i].tree && i != y) look(std::min(i, x), std::max(i, x));
        }
        from.tree = nullptr;
      }
      return parts[0];
    }
    /// Puts one part behind the other, and turns them around so that relations which are joined meet, if that is possible.
    void connect(Part& a, Part& b) const {
      const auto meet = [&](uint32_t x, uint32_t y) { return j_.neighbors[x] >> y & 1; };
      const auto turn = [](Part& p) { std::reverse(p.relations.begin(), p.relations.begin() + p.count); };
      const uint32_t first = a.relations[0], last = a.relations[a.count - 1], start = b.relations[0], end = b.relations[b.count - 1];
      if (!meet(last, start)) {
        if (meet(last, end)) turn(b);
        else if (meet(first, start)) turn(a);
        else if (meet(first, end)) turn(a), turn(b);
      }
      std::ranges::copy_n(b.relations.begin(), b.count, a.relations.begin() + a.count);
      a.count += b.count, a.near |= b.near;
    }
    /// Keeps the parts of this tree, whose relations begin here in the line.
    void place(const Part& line, const Tree& t, uint32_t first) {
      at(first, static_cast<uint32_t>(std::popcount(t.set))) = &t;
      if (!t.probe) return;
      const bool inFront = t.probe->set >> line.relations[first] & 1;
      const Tree &a = inFront ? *t.probe : *t.build, &b = inFront ? *t.build : *t.probe;
      place(line, a, first), place(line, b, first + static_cast<uint32_t>(std::popcount(a.set)));
    }
    Planner& planner_;
    const Joins& j_;
    const uint32_t n_;
    uint32_t pairs_ = 0;
    std::pmr::vector<const Tree*> best_; // for each part of the line
  };

  const Tree* chooseOrder(Joins& j) { return noted(j, findOrder(j)); }
  const Tree* noted(const Joins& j, const Tree* t) {
    if (options_.notes && t->probe) note("joins: {}, {:.0f} us and about {:.0f} rows", orderOf(j, *t), t->cost / 1e3, t->rows);
    return t;
  }
  /// Those who read come first, and then the tables they look into.
  std::string orderOf(const Joins& j, const Tree& t) const {
    if (!t.probe) return nameOf(*j.inner[static_cast<size_t>(std::countr_zero(t.set))]);
    const std::string build = orderOf(j, *t.build);
    return std::format("{} x {}", orderOf(j, *t.probe), t.build->probe ? "(" + build + ")" : build);
  }
  /// The order that is the fastest, also for groups with these keys if there are any that can be in the table of a join.
  const Tree* findOrder(Joins& j, const Exs* keys = nullptr) {
    const auto n = static_cast<uint32_t>(j.inner.size());
    if (n == 1) return leafTree(j, 0);
    j.uniques.clear();
    for (const Edge& e : j.edges) j.neighbors[e.ra] |= 1u << e.rb, j.neighbors[e.rb] |= 1u << e.ra;
    for (uint32_t i = 0; i < n; ++i)
      q_.forEachUnique(*j.inner[i], [&](std::span<const Ex* const> columns) {
        Joins::Unique u{.relation = i, .partners = {}, .count = static_cast<uint32_t>(columns.size())};
        if (columns.size() > u.partners.size()) return;
        for (size_t c = 0; c < columns.size(); ++c)
          for (const Edge& e : j.edges) {
            if (e.ra == i && e.a == columns[c]) u.partners[c] |= 1u << e.rb;
            if (e.rb == i && e.b == columns[c]) u.partners[c] |= 1u << e.ra;
          }
        j.uniques.push_back(u);
      });
    // All combinations of parts that nothing connects.
    for (uint32_t i = 1; i < n; ++i) {
      uint32_t reached = 1;
      for (uint32_t before = 0; before != reached;) {
        before = reached;
        for (uint32_t s = reached; s; s &= s - 1) reached |= j.neighbors[static_cast<size_t>(std::countr_zero(s))];
      }
      const uint32_t missing = ((n == 32 ? 0 : 1u << n) - 1) & ~reached;
      if (!missing) break;
      const auto other = static_cast<uint32_t>(std::countr_zero(missing));
      j.neighbors[0] |= 1u << other, j.neighbors[other] |= 1;
    }
    if (options_.searchOrder) {
      const auto find = [&](auto&& search) {
        const Tree* const fastest = search.run();
        return keys && options_.orderToFuse != Use::Never && !fusible(j, *fastest, *keys) ? search.withGroups(*keys) : fastest;
      };
      Search search(*this, j);
      const uint32_t pairs = n > kMaxSearched ? UINT32_MAX : search.pairs(options_.mostPairs);
      if (pairs <= options_.mostPairs && n <= kMaxSearched) {
        if (options_.notes) note("order of {} relations: the best of all, from {} pairs", n, pairs);
        return find(search);
      }
      Line line(*this, j);
      const Tree* const found = find(line);
      if (options_.notes) note("order of {} relations: the best of a line, from {} pairs instead of more than {}", n, line.pairs(), options_.mostPairs);
      return found;
    }

    // As they are written, as long as something connects them; the larger side is read and the other one is the table.
    const Tree* t = leafTree(j, 0);
    for (uint64_t left = ((uint64_t{1} << n) - 1) & ~uint64_t{1}; left;) {
      for (uint64_t s = left; s; s &= s - 1) {
        const auto i = static_cast<uint32_t>(std::countr_zero(s));
        if (!(j.neighbors[i] & t->set)) continue;
        const Tree* leaf = leafTree(j, i);
        const double rows = joinedRows(j, *t, *leaf);
        const Tree a = join(j, *t, *leaf, rows), b = join(j, *leaf, *t, rows);
        t = newTree(a.cost <= b.cost ? a : b);
        left &= ~(uint64_t{1} << i);
        break;
      }
    }
    return t;
  }

  // ---- Joins ----------------------------------------------------------------------------------------

  /// Whether the loop has to test it, because vectors only compare columns with values that all rows have in common.
  static bool needsLoop(const Ex* e) {
    return e->kind == Kind::Binary && (e->binary == BinaryOp::Or || (e->binary >= BinaryOp::Less && e->binary < BinaryOp::And && !isFixed(e->a) && !isFixed(e->b)));
  }
  void applyLate(Pipe& p) { filter(p, p.late), p.late.clear(); }
  /// Whether the rows of `p` look for a partner before it is clear that they pass: a look into a small table costs less than
  /// a condition that is true now and then, which the processor cannot predict. A row finds `partners` in `b`.
  bool isBetterLate(const Pipe& p, const Pipe& b, std::span<const KeyPair> pairs, double partners) {
    if (p.late.empty() || pairs.empty() || options_.lateFilters == Use::Never) return false;
    if (std::ranges::any_of(pairs, [](const KeyPair& k) { return k.probe->kind != Kind::Column; })) return false; // it could fail for rows that do not pass
    if (options_.lateFilters == Use::IfPossible) return true;
    const auto jump = [](double taken) { return kMisprediction * std::min(taken, 1 - taken); };
    const double passed = selectivity(p.late), found = std::min(partners, 1.0), test = .5 + jump(std::min(passed, 1.0));
    TableSize t{.rows = std::max(b.rows, 1.0), .combinations = 1, .bytes = 4, .probes = p.rows, .found = p.rows * found};
    for (const KeyPair& k : pairs) t.combinations *= valuesOf(k.build);
    const double look = (isBetterDirect(t) ? .5 + access(t.direct()) : 1 + access(t.buckets()) + found * (1 + access(t.entries()))) + jump(found);
    return look + partners * test < test + passed * look;
  }

  /// The rows of a relation that pass these conditions, which are about nothing else. Some of them can be left for later.
  Pipe* leaf(const Relation& r, std::span<const Ex* const> conditions, bool canWait = false) {
    Pipe* p;
    if (r.block) {
      Pipe* inner = planBlock(*r.block, false);
      if (std::ranges::any_of(r.block->select, [&](const Ex* e) { return e->uses & widened_; })) widened_ |= r.bit();
      p = newPipe();
      p->node = inner->node, p->rows = inner->rows, p->groups = inner->groups, p->passed = inner->passed;
      p->sources.push_back({.kind = Source::Kind::Block, .relations = r.bit(), .node = {}, .inner = inner, .block = r.block});
    } else {
      p = newPipe();
      p->node = plan_.add(Scan{r.table});
      p->rows = static_cast<double>(q_.tables[r.table].table()->rows());
      p->sources.push_back({.kind = Source::Kind::Table, .relations = r.bit(), .node = p->node});
    }
    if (estimated_.size() <= r.id) estimated_.resize(q_.relations.size());
    estimated_[r.id] = p->rows;
    p->roots = r.bit();
    if (!conditions.empty()) {
      const double before = p->rows;
      p->rows *= selectivity(conditions);
      if (!r.block) filtered_ += before, kept_ += p->rows;
      Exs now(arena_);
      for (const Ex* e : conditions) (canWait && !r.block && needsLoop(e) ? p->late : now).push_back(e);
      filter(*p, now);
    }
    return p;
  }

  /// Splits conditions into those about one relation and others.
  Joins prepare(Block& block) {
    Joins j(arena_);
    j.block = &block;
    Exs where(block.where, arena_);
    std::pmr::vector<Relation*> subqueries(arena_); // that can be joined in any order
    for (Relation* r : block.relations) (r->join != Join::Inner ? j.others : r->block && r->block->groups ? subqueries : j.inner).push_back(r);
    if (j.inner.size() + subqueries.size() > 32) throw SqlError("a query can only join 32 tables");
    if (j.inner.empty() && subqueries.empty()) throw SqlError("a query needs a table");
    if (options_.deriveEqualities) deriveEqualities(where);
    Exs local(arena_);
    const auto addLeaf = [&] {
      const size_t i = j.leaves.size();
      local.clear();
      for (const Ex* e : where)
        if (e->uses == j.inner[i]->bit() || (!e->uses && i == 0)) local.push_back(e);
      j.leaves.push_back(leaf(*j.inner[i], local, true));
    };
    while (j.leaves.size() < j.inner.size()) addLeaf();
    for (Relation* r : subqueries) { // the groups that a few rows need are best made for these
      const auto few = std::ranges::find_if(j.leaves, [&](Pipe* p) {
        settle(j, *p, false);
        const On on = split(where, *r, p->relations());
        if (!restricts(*p, *r, on) || !isUnique(*p, swapped(on.pairs))) return false;
        std::erase_if(where, [&](const Ex* e) { return std::ranges::contains(on.inside, e) || std::ranges::contains(on.used, e); });
        applyLate(*p);
        attachRestricted(*p, *r, on);
        return true;
      });
      if (few == j.leaves.end()) j.inner.push_back(r), addLeaf();
    }
    for (const Ex* e : where) {
      if (!e->uses || (std::has_single_bit(e->uses) && j.of(e->uses))) continue;
      j.rest.push_back(e);
      if (!isEquality(e) || !std::has_single_bit(e->a->uses) || !std::has_single_bit(e->b->uses)) continue;
      const uint32_t a = j.of(e->a->uses), b = j.of(e->b->uses);
      if (a && b && a != b) j.edges.push_back({e, e->a, e->b, static_cast<uint32_t>(std::countr_zero(a)), static_cast<uint32_t>(std::countr_zero(b)), equalAs(e->a) == equalAs(e->b) ? equalAs(e->a) : 0});
    }
    for (Pipe* p : j.leaves) settle(j, *p, j.inner.size() == 1);
    return j;
  }

  /// Takes the equalities that connect two sets of relations.
  std::pmr::vector<KeyPair> takePairs(Joins& j, uint64_t probe, uint64_t build) {
    std::pmr::vector<KeyPair> pairs(arena_);
    std::erase_if(j.rest, [&](const Ex* e) {
      if (!isEquality(e)) return false;
      const auto fits = [&](const Ex* a, const Ex* b) { return a->uses && b->uses && !(a->uses & ~probe) && !(b->uses & ~build); };
      if (fits(e->a, e->b)) return pairs.push_back({e->a, e->b}), true;
      if (fits(e->b, e->a)) return pairs.push_back({e->b, e->a}), true;
      return false;
    });
    return pairs;
  }

  Pipe* build(Joins& j, const Tree& t) {
    const auto leafOf = [&](const Tree& x) { return j.leaves[static_cast<size_t>(std::countr_zero(x.set))]; };
    if (!t.probe) return applyLate(*leafOf(t)), leafOf(t);
    Pipe* p = t.probe->probe ? build(j, *t.probe) : leafOf(*t.probe);
    Pipe* b = build(j, *t.build);
    auto pairs = takePairs(j, p->relations(), b->relations());
    const bool waits = isBetterLate(*p, *b, pairs, t.rows / std::max(p->rows, 1.0));
    if (waits) p->rows /= selectivity(p->late), note("{}: compares its columns after the join with {}", nameOf(*j.inner[static_cast<size_t>(std::countr_zero(t.probe->set))]), orderOf(j, *t.build));
    else applyLate(*p);
    probe(*p, b, std::move(pairs), Join::Inner);
    applyLate(*p);
    p->rows = t.rows;
    settle(j, *p, false);
    return p;
  }
  /// Applies all conditions for which everything is there, and other joins if they drop many rows or no inner join is left.
  void settle(Joins& j, Pipe& p, bool isLast) {
    for (bool again = true; std::exchange(again, false);) {
      const uint64_t here = p.relations();
      Exs conditions(arena_);
      std::erase_if(j.rest, [&](const Ex* e) { return !(e->uses & ~here) && (conditions.push_back(e), true); });
      if (!conditions.empty()) p.rows *= selectivity(conditions), filter(p, conditions);
      // Those that drop rows come first.
      for (const bool drops : {true, false}) {
        const auto r = std::ranges::find_if(j.others, [&](const Relation* r) {
          uint64_t uses = 0;
          for (const Ex* e : r->on) uses |= e->uses;
          uses &= ~r->bit();
          return !(uses & ~here) && (r->join == Join::Semi || r->join == Join::Anti) == drops && (isLast || dropsMany(*r));
        });
        if (r == j.others.end()) continue;
        Relation* next = *r;
        j.others.erase(r);
        attach(j, p, *next);
        again = true;
        break;
      }
    }
  }

  /// The conditions of a join of another kind.
  struct On {
    explicit On(std::pmr::memory_resource* arena) : inside(arena), residual(arena), used(arena), pairs(arena) {}
    Exs inside, residual, used; // about the relation alone; that compare it in another way; that are in `pairs`
    std::pmr::vector<KeyPair> pairs;
    const Ex* onlyIf = nullptr; // about the other side alone
  };
  /// Those with a relation outside of `known` are left out.
  On split(std::span<const Ex* const> conditions, const Relation& r, uint64_t known = ~uint64_t{0}) {
    On on(arena_);
    for (const Ex* e : conditions) {
      if (e->uses & ~(known | r.bit()) || (~known && !(e->uses & r.bit()))) continue;
      if (!(e->uses & ~r.bit())) {
        on.inside.push_back(e);
      } else if (!(e->uses & r.bit())) {
        on.onlyIf = on.onlyIf ? x_.both(on.onlyIf, e) : e;
      } else if (isEquality(e) && e->a->uses == r.bit() && !(e->b->uses & r.bit())) {
        on.pairs.push_back({e->b, e->a}), on.used.push_back(e);
      } else if (isEquality(e) && e->b->uses == r.bit() && !(e->a->uses & r.bit())) {
        on.pairs.push_back({e->a, e->b}), on.used.push_back(e);
      } else {
        on.residual.push_back(e);
      }
    }
    return on;
  }
  /// Whether the join is better done before others.
  bool dropsMany(const Relation& r) {
    const On on = split(r.on, r);
    if (r.join != Join::Semi || !on.residual.empty() || on.pairs.empty()) return false;
    double rows = 1e18; // that it has at least
    if (!r.block) rows = static_cast<double>(q_.tables[r.table].table()->rows());
    else if (r.block->having.empty()) return false;
    else for (const Relation* x : r.block->relations) rows = std::min(rows, rowsIn(*x));
    double partners = rows * selectivity(on.inside);
    if (r.block) partners *= selectivity(r.block->having, rowsIn(r) / groupsOf(r.block->keys, rowsIn(r)));
    for (const KeyPair& k : on.pairs) partners *= r.block ? notNull(k.probe) / distinct(k.probe) : equality(k.probe, k.build);
    return partners < .5;
  }
  /// How many rows a relation has before anything is filtered, or the largest one in its block.
  double rowsIn(const Relation& r) const {
    if (!r.block) return static_cast<double>(q_.tables[r.table].table()->rows());
    double most = 1;
    for (const Relation* x : r.block->relations) most = std::max(most, rowsIn(*x));
    return most;
  }
  /// Whether all workers can add to it at the same time.
  static bool canBeInEntry(const Ex* aggregate) {
    const Function f = aggregate->function;
    if (f == Function::CountRows || f == Function::Count) return true;
    return f == Function::Min || f == Function::Max ? canBeKey(aggregate->a) && aggregate->a->type.kind != TypeKind::Bool : !isDouble(aggregate->a);
  }
  bool isWorthRestricting(double keys, double rows) const {
    return options_.restrictGroups == Use::IfPossible || (options_.restrictGroups == Use::IfFaster && keys * kFewerRows < rows);
  }
  /// Whether a subquery only needs the groups that the few rows of `p` look for.
  bool restricts(const Pipe& p, const Relation& r, const On& on) {
    if (options_.restrictGroups == Use::Never || !r.block || (r.join != Join::Inner && !on.residual.empty()) || on.pairs.empty() || on.onlyIf) return false;
    const Block& block = *r.block;
    if (!block.groups || block.distinct || block.limit != UINT64_MAX || block.offset || block.keys.empty() || block.keys.size() != block.groupBy.size() || on.pairs.size() != block.keys.size()) return false;
    for (const auto& [known, pipe] : finished_)
      if (known == &block) return false;
    if (std::ranges::count(q_.relations, &block, &Relation::block) > 1) return false; // somebody else needs all of them
    for (const Ex* key : block.keys)
      if (!canBeKey(key) || std::ranges::none_of(on.pairs, [&](const KeyPair& k) { return k.build->kind == Kind::Column && block.select[k.build->column] == key && k.probe->type == key->type; })) return false;
    bool fits = true;
    const auto look = [&](const Ex* e) { forEachAggregate(e, [&](const Ex* a) { fits &= !a->distinct && canBeInEntry(a); }); };
    for (const Ex* e : block.select) look(e);
    for (const Ex* e : block.having) look(e);
    for (const KeyPair& k : on.pairs) fits &= !(widthOf(k.probe, k.build) >> 62) && widthOf(k.probe, k.build) <= 2 * widthOf(k.build, k.build);
    return fits && isWorthRestricting(p.rows, rowsIn(r));
  }

  /// The rows of `p` are a table, and the rows of `input` that find an entry add to its group. `pairs` has the keys of `input`
  /// and those of `p`, of which each combination may come once.
  Pipe* groupsIn(Pipe& p, Pipe& input, const std::pmr::vector<KeyPair>& pairs, Duplicates duplicates) { return groupsIn(p, input, pairs, tableOfGroups(p, pairs, duplicates, input)); }
  NodeId tableOfGroups(Pipe& p, const std::pmr::vector<KeyPair>& pairs, Duplicates duplicates, const Pipe& prober) {
    std::pmr::vector<ExprId> keys(arena_);
    for (const KeyPair& k : pairs) keys.push_back(value(p, k.build));
    return addTable(p, keys, pairs, duplicates, prober, prober.rows, true);
  }
  Pipe* groupsIn(Pipe& p, Pipe& input, const std::pmr::vector<KeyPair>& pairs, NodeId table) {
    std::pmr::vector<ExprId> mine(arena_);
    for (const KeyPair& k : pairs) mine.push_back(value(input, k.probe));
    Pipe* groups = newPipe();
    groups->node = groups->groups = plan_.add(GroupJoin{input.node, table, plan_.list(mine)});
    groups->rows = p.rows, groups->perGroup = input.rows / std::max(p.rows, 1.0), groups->roots = p.roots;
    groups->sources.push_back({.kind = Source::Kind::Entry, .relations = p.relations(), .node = groups->node, .build = table, .inner = &p});
    groups->sources.push_back({.kind = Source::Kind::Groups, .relations = input.relations(), .node = groups->node, .inner = &input, .pairs = keep(pairs)});
    return groups;
  }
  /// Joins with a subquery of groups, but makes only those that some row looks for.
  void attachRestricted(Pipe& p, Relation& r, const On& on) {
    Block& block = *r.block;
    note("{}: only the groups that about {:.0f} rows look for", nameOf(r), p.rows);
    const bool isJoin = isUnique(p, swapped(on.pairs)) && !p.multiplies; // then the groups are in the entries of these rows
    Pipe* rows = isJoin ? newPipe(p) : materialize(*newPipe(p));         // else they look for their group later
    Pipe* wanted = newPipe(*rows);
    const Duplicates duplicates = isJoin ? Duplicates::Refuse : Duplicates::Drop;
    std::pmr::vector<KeyPair> pairs(arena_); // of its keys
    for (const KeyPair& k : on.pairs) pairs.push_back({block.select[k.build->column], k.probe});

    Joins j = prepare(block);
    const Tree* order = findOrder(j);
    std::optional<NodeId> table;
    if (const auto early = restrictsEarly(j, *wanted, pairs, *order)) {
      Pipe& leaf = *j.leaves[early->leaf];
      std::pmr::vector<ExprId> keys(arena_);
      for (const KeyPair& k : pairs) keys.push_back(value(leaf, k.probe));
      table = tableOfGroups(*wanted, pairs, duplicates, leaf);
      leaf.node = plan_.add(HashProbe{leaf.node, *table, plan_.list(keys), Join::Semi});
      leaf.groups = {UINT32_MAX}, leaf.rows = early->rows, order = early->order;
      note("{}: looks for its groups where {} is read, which leaves about {:.0f} rows", nameOf(r), nameOf(*j.inner[early->leaf]), leaf.rows);
    }
    Pipe* input = build(j, *noted(j, order));
    settle(j, *input, true);
    if (!j.others.empty() || !j.rest.empty()) throw SqlError("a join has no condition that connects it with the others");
    if (estimated_.size() <= r.id) estimated_.resize(q_.relations.size());
    estimated_[r.id] = p.rows;
    for (const KeyPair& k : on.pairs)
      if (k.probe->lo < k.build->lo || k.probe->hi > k.build->hi) widened_ |= r.bit();

    Pipe* groups = groupsIn(*wanted, *input, pairs, table ? *table : tableOfGroups(*wanted, pairs, duplicates, *input));
    const Source entry = groups->sources[0];
    filter(*groups, block.having);
    Pipe* b = newPipe();
    b->node = groups->node, b->groups = groups->groups, b->passed = groups->passed, b->rows = groups->rows * selectivity(block.having, groups->perGroup), b->roots = r.bit();
    b->sources.push_back({.kind = Source::Kind::Block, .relations = r.bit(), .node = {}, .inner = groups, .block = &block});
    filter(*b, on.inside);
    if (isJoin) {
      p = *b;
      p.sources.push_back(entry);
      p.roots |= rows->roots;
      return;
    }
    p = *rows;
    probe(p, b, on.pairs, Join::Inner, true);
  }
  /// Looking for the groups of a subquery before its other joins.
  struct Early {
    uint32_t leaf; // that has all keys
    double rows;   // that are left of it
    const Tree* order;
  };
  /// Returns it if that is better than after all joins, which is where `late` ends. The rows of a pipeline look only once.
  std::optional<Early> restrictsEarly(Joins& j, const Pipe& wanted, std::span<const KeyPair> pairs, const Tree& late) {
    if (options_.restrictEarly == Use::Never || !late.probe) return std::nullopt;
    const auto at = std::ranges::find_if(j.leaves, [&](const Pipe* p) { return std::ranges::all_of(pairs, [&](const KeyPair& k) { return k.probe->kind == Kind::Column && !(k.probe->uses & ~p->relations()); }); });
    if (at == j.leaves.end()) return std::nullopt;
    Early e{.leaf = static_cast<uint32_t>(at - j.leaves.begin()), .rows = 0, .order = nullptr};
    double& rows = (*at)->rows;
    const double before = rows;
    TableSize t{.rows = std::max(wanted.rows, 1.0), .combinations = 1, .bytes = 16, .probes = 0, .found = 0};
    double partners = wanted.rows;
    for (const KeyPair& k : pairs) t.combinations *= valuesOf(k.build), partners *= equality(k.probe, k.build);
    partners = std::min(partners, 1.0);
    const auto look = [&](double probes, double share) { return t.probes = probes, t.found = probes * share, costOf(t, true); };
    e.rows = rows = before * partners;
    e.order = findOrder(j);
    rows = before;
    const double cost = e.order->cost + look(before, partners) + (readBy(*e.order) == e.leaf ? 0 : look(e.order->rows, 1));
    if (options_.restrictEarly == Use::IfFaster && cost >= late.cost + look(late.rows, partners)) return std::nullopt;
    return e;
  }

  /// A join of another kind.
  void attach(Joins& j, Pipe& p, Relation& r) {
    applyLate(p);
    On on = split(r.on, r);
    auto& [inside, residual, used, pairs, onlyIf] = on;
    if (r.join == Join::Semi && restricts(p, r, on)) return attachRestricted(p, r, on);
    if (!residual.empty()) return attachWith(j, p, r, on);
    Pipe* b = leaf(r, inside);
    const double after = rowsAfter(p.rows, b->rows, r, pairs);
    if (r.join == Join::Semi && !onlyIf && !pairs.empty() && p.rows * 4 < b->rows && isUnique(p, swapped(pairs)) && std::ranges::all_of(pairs, [](const KeyPair& k) { return canBeKey(k.probe); }) && choosePairs(pairs) == pairs.size()) {
      note("{}: finds the few rows that it needs in the rows before it", nameOf(r));
      keepFound(p, *b, pairs), p.rows = after;
      return;
    }
    probe(p, b, std::move(pairs), r.join, r.single, onlyIf);
    p.rows = after;
    if (r.join == Join::Mark) p.sources.back().mark = r.id, p.sources.back().relations = r.bit();
  }
  /// How many of `rows` are left after a join with so many.
  double rowsAfter(double rows, double partners, const Relation& r, const std::pmr::vector<KeyPair>& pairs) {
    for (const KeyPair& k : pairs) partners *= equality(k.probe, k.build); // for a row
    const double found = std::clamp(partners, 0.01, 1.0);
    if (r.join == Join::Semi) return rows * found;
    if (r.join == Join::Anti) return rows * std::max(1 - found, .1);
    return r.join == Join::Outer ? rows * std::max(partners, 1.0) : rows;
  }
  std::pmr::vector<KeyPair> swapped(const std::pmr::vector<KeyPair>& pairs) {
    std::pmr::vector<KeyPair> all(arena_);
    for (const KeyPair& k : pairs) all.push_back({k.build, k.probe});
    return all;
  }

  /// A semi join the other way around: the rows of `p` are the table, and `b` marks those that it finds.
  void keepFound(Pipe& p, Pipe& b, const std::pmr::vector<KeyPair>& pairs) {
    Pipe* before = p.multiplies ? materialize(*newPipe(p)) : newPipe(p);
    std::pmr::vector<ExprId> mine(arena_), theirs(arena_);
    for (const KeyPair& k : pairs) mine.push_back(value(*before, k.probe)), theirs.push_back(value(b, k.build));
    const NodeId build = addTable(*before, mine, swapped(pairs), Duplicates::Refuse, b, b.rows, true);
    p.node = plan_.add(GroupJoin{b.node, build, plan_.list(theirs)});
    p.sources.clear();
    p.sources.push_back({.kind = Source::Kind::Entry, .relations = before->relations(), .node = p.node, .build = build, .inner = before});
  }

  /// The expression with other relations that have the same columns.
  using Names = std::pmr::vector<std::pair<const Relation*, const Relation*>>;
  const Ex* renamed(const Ex* e, const Names& names) {
    return x_.replace(e, [&](const Ex* part) -> const Ex* {
      if (part->kind != Kind::Column) return nullptr;
      const auto at = std::ranges::find(names, part->relation, [](const auto& n) { return n.first->id; });
      return at == names.end() ? nullptr : x_.column(at->second->id, part->column, part->type, part->nullable, part->lo, part->hi);
    });
  }
  /// A subquery with a condition that compares one of its values with one of the other side.
  struct Comparison {
    const Relation* relation;
    On on;
    const Ex *own = nullptr, *other = nullptr;
    BinaryOp op = BinaryOp::Less;
    bool swaps = false;                          // it is `other op own`
    const Ex *least = nullptr, *most = nullptr;  // of its values for each key. They tell whether there is a partner
  };
  /// Returns false if the conditions are of another kind. Their columns are those of `table`.
  static bool isComparison(Comparison& c, const Relation& table) {
    const Ex* e = c.on.residual.size() == 1 ? c.on.residual[0] : nullptr;
    if (!e || c.on.pairs.empty() || (c.relation->join != Join::Semi && c.relation->join != Join::Anti)) return false;
    if (e->kind != Kind::Binary || e->binary < BinaryOp::Less || e->binary == BinaryOp::Equal || e->binary >= BinaryOp::And) return false;
    c.op = e->binary, c.swaps = e->b->uses == table.bit();
    c.own = c.swaps ? e->b : e->a, c.other = c.swaps ? e->a : e->b;
    return c.own->uses == table.bit() && !(c.other->uses & table.bit()) && canBeKey(c.own);
  }
  /// Joins with such a subquery, and with all others that read the same table and have the same keys: one pass over it is
  /// enough, where each of them has values of its own, which are null in the rows that it does not want.
  void attachWith(Joins& j, Pipe& p, const Relation& r, const On& on) {
    std::pmr::vector<Comparison> all(arena_);
    all.push_back({&r, on});
    if (!isComparison(all[0], r)) throw SqlError(r.join == Join::Outer ? "an outer join is only supported with equalities between both sides" : "a subquery refers to the query around it in a way that is not supported");
    const auto& pairs = on.pairs;
    // Only for columns, because the value is computed in all rows, and another one could fail where its conditions do not hold.
    if (options_.shareReads && r.table != UINT32_MAX && !on.onlyIf && all[0].own->kind == Kind::Column)
      std::erase_if(j.others, [&](const Relation* x) {
        if (x->table != r.table) return false;
        Exs conditions(arena_);
        for (const Ex* e : x->on) conditions.push_back(renamed(e, Names({{x, &r}}, arena_)));
        Comparison c{x, split(conditions, r)};
        const auto isPair = [&](const KeyPair& k) { return std::ranges::any_of(pairs, [&](const KeyPair& o) { return o.probe == k.probe && o.build == k.build; }); };
        if (c.on.onlyIf || c.on.pairs.size() != pairs.size() || !std::ranges::all_of(c.on.pairs, isPair) || !isComparison(c, r) || c.own->kind != Kind::Column || c.other->uses & ~p.relations()) return false;
        note("{}: in the same pass as {}", nameOf(*x), nameOf(r));
        all.push_back(std::move(c));
        return true;
      });

    // The rows that all of them want, or at least one.
    Exs common(arena_);
    for (const Ex* e : on.inside)
      if (std::ranges::all_of(all, [&](const Comparison& c) { return std::ranges::contains(c.on.inside, e); })) common.push_back(e);
    const Ex* any = nullptr;
    bool wantsAll = false;
    Exs aggregates(arena_);
    for (Comparison& c : all) {
      const Ex* wants = nullptr;
      for (const Ex* e : c.on.inside)
        if (!std::ranges::contains(common, e)) wants = wants ? x_.both(wants, e) : e;
      wantsAll |= !wants;
      if (wants) any = any ? x_.either(any, wants) : wants, c.own = x_.choose(wants, c.own, x_.null(c.own->type));
      for (const auto& [f, to] : {std::pair(Function::Min, &c.least), std::pair(Function::Max, &c.most)}) {
        *to = x_.aggregate(f, c.own, false);
        if (!std::ranges::contains(aggregates, *to)) aggregates.push_back(*to);
      }
    }
    if (!wantsAll) common.push_back(any);
    Pipe& b = *leaf(r, common);
    const double before = rowsOf(r);
    p.rows = rowsAfter(p.rows, r.block ? b.rows : before * selectivity(on.inside), r, pairs);

    Exs keys(arena_);
    for (const KeyPair& k : pairs) keys.push_back(k.build);
    Pipe* groups;
    if (isWorthRestricting(p.rows, b.rows) && !on.onlyIf && std::ranges::all_of(pairs, [](const KeyPair& k) { return canBeKey(k.build) && k.build->type == k.probe->type; })) {
      note("{}: only the groups that about {:.0f} rows look for", nameOf(r), p.rows);
      Pipe* rows = materialize(*newPipe(p));
      groups = groupsIn(*newPipe(*rows), b, swapped(pairs), Duplicates::Drop);
      groups->sources.erase(groups->sources.begin() + 1, groups->sources.end());
      groups->sources.push_back({.kind = Source::Kind::Groups, .relations = r.bit(), .node = groups->node, .inner = &b, .pairs = keep(swapped(pairs))});
      p = *rows;
    } else {
      groups = newPipe();
      groups->rows = groupsOf(keys, b.rows);
      const Grouping grouping = chooseGrouping(b, keys, aggregates, groups->rows);
      groups->node = plan_.add(Aggregate{b.node, valuesOf(b, keys), grouping, grouping == Grouping::Shared && readsFirst(mostCommon(keys, true))});
      if (isDirect(grouping)) groups->groups = groups->node;
      note("{}: the smallest and the largest value for each key {}, about {:.0f}", nameOf(r), nameOf(grouping), groups->rows);
      groups->sources.push_back({.kind = Source::Kind::Groups, .relations = r.bit(), .node = groups->node, .inner = &b, .keys = keep(keys)});
    }
    groups->roots = r.bit();
    const bool needsOne = std::ranges::any_of(all, [](const Comparison& c) { return c.relation->join == Join::Semi; });
    probe(p, groups, pairs, needsOne ? Join::Inner : Join::Outer, true, on.onlyIf);

    std::pmr::vector<ExprId> conditions(arena_);
    for (const Comparison& c : all) {
      const Value with = of(value(p, c.other));
      const auto holds = [&](const Ex* bound) {
        const Value kept = of(value(p, bound));
        return c.swaps ? with.with(c.op, kept) : kept.with(c.op, with);
      };
      // x < y for some x if it is for the smallest one, and y < x if it is for the largest one.
      const Value found = c.op == BinaryOp::NotEqual ? holds(c.least) || holds(c.most) : holds(c.swaps ? c.most : c.least);
      const Value yes = of(fixed(x_.constant(typeOf<bool>(), 1))), no = of(fixed(x_.constant(typeOf<bool>(), 0)));
      conditions.push_back(c.relation->join == Join::Semi ? found.id() : found.choose(no, yes).id());
      if (c.relation != &r) p.rows = rowsAfter(p.rows, before * selectivity(c.on.inside), *c.relation, pairs);
    }
    p.node = plan_.add(Filter{p.node, plan_.list(conditions)}), p.groups = {UINT32_MAX};
  }

  // ---- Groups ---------------------------------------------------------------------------------------

  bool fitArray(std::span<const Ex* const> keys) const {
    double combinations = 1;
    for (const Ex* k : keys) combinations *= canBeKey(k) && !(k->uses & widened_) ? valuesOf(k) + 1 : 1e18;
    return options_.arrays && combinations <= kMaxGroupsInArray;
  }
  /// Which kind of hash table. A worker looks for the group of a row among those that it has seen last, which is good if there
  /// are not many more, or if rows of the same group follow each other.
  Grouping inHashTable(const Pipe& input, std::span<const Ex* const> keys, double groups) const {
    const bool inOrder = keys.size() == 1 && isInOrder(keys[0], readBy(input));
    const bool isFaster = input.rows < groups * kRowsToLookFor ? groups >= kManyGroups : groups > kGroupsOfWorker && !inOrder;
    return options_.partition == Use::IfPossible || (isFaster && options_.partition != Use::Never) ? Grouping::Partitioned : Grouping::Hash;
  }
  /// Where the groups go. `aggregates` are all that somebody may want to know about them, `input` is what they are made of,
  /// which are groups as well for the `second` ones.
  Grouping chooseGrouping(const Pipe& input, std::span<const Ex* const> keys, std::span<const Ex* const> aggregates, double groups, bool second = false) {
    if (keys.empty()) return Grouping::Array;
    double combinations = 1, states = 1;
    bool canBeArray = true, canBeShared = options_.shared != Use::Never, canBeLocal = options_.own != Use::Never;
    for (const Ex* k : keys) combinations *= valuesOf(k) + 1, canBeArray &= canBeKey(k) && !(k->uses & widened_);
    double most = 0; // rows
    for (const Relation* r : q_.relations)
      if (r->table != UINT32_MAX) most = std::max(most, static_cast<double>(q_.tables[r->table].table()->rows()));
    for (const Ex* a : aggregates) {
      const bool counts = a->function == Function::Count || a->function == Function::CountRows;
      const bool adds = a->function == Function::Sum || a->function == Function::Average;
      if (a->a) states += !counts + ((counts || adds) && a->a->nullable); // and how many are not null
      else states += second; // the sum of all rows, apart from how many first groups there are
      if (second && !a->distinct) canBeLocal &= counts && most * most < 0x1p62; // it adds up what the first groups have
      if (counts) continue;
      canBeShared &= canBeKey(a->a) && a->a->type.kind != TypeKind::Bool;
      canBeLocal &= adds && a->a->lo >= 0 && !input.grows && static_cast<double>(a->a->hi) * most < 0x1p62;
    }
    const bool isCounted = keys.size() == 1 && isCount(keys[0]); // the largest count is known when the pipeline begins
    if (fitArray(keys) && (combinations <= kFewGroups || !canBeShared)) return Grouping::Array;
    if (!canBeArray || !canBeShared) return inHashTable(input, keys, groups);
    const double bytes = states * 8, workers = std::max(options_.workers, 1u), limit = static_cast<double>(memoryLimit()) / 8;
    if (isCounted) combinations = std::min(combinations, most);
    const double shared = combinations * bytes, hashed = groups * (bytes + 32);
    if (shared * (isCounted ? workers : 1) > limit || combinations > 0x1p31) return inHashTable(input, keys, groups);
    const double waiting = contention(input.rows, mostCommon(keys, true));
    bool local = canBeLocal && states <= 4 && (isCounted || ((options_.own == Use::IfPossible || input.rows >= combinations * kRowsToAddUp || waiting > shared * workers * kToAddUp) && shared * workers <= limit));
    if (local) {
      for (const Ex* a : aggregates) states += a->a && !a->a->nullable && canBeNull(input, a->a);
      local = states <= 4;
    }
    note("{:.0f} rows with {:.0f} of {:.0f} possible groups: {:.0f} KB in an array, {:.0f} KB in a hash table", input.rows, groups, combinations, shared / 1024, hashed / 1024);
    if (isCounted || options_.shared == Use::IfPossible || shared <= std::max(kSmallTable, hashed * kMostEmpty)) return local ? Grouping::Local : Grouping::Shared;
    return inHashTable(input, keys, groups);
  }
  /// Whether what the plan computes for it can be null. Instead of the key of a join it can take the other one, which is null
  /// in rows that have no partner, and the plan does not know that they are gone.
  static bool canBeNull(const Pipe& p, const Ex* e) {
    return e->nullable || std::ranges::any_of(p.sources, [&](const Source& s) {
      return std::ranges::any_of(s.pairs, [&](const KeyPair& k) { return k.build->uses & e->uses && canBeNull(p, k.probe); }) || (s.inner && canBeNull(*s.inner, e)) || (s.view && canBeNull(*s.view, e));
    });
  }
  /// Whether it is how many rows some groups have, or zero instead of null.
  bool isCount(const Ex* e) const {
    switch (e->kind) {
    case Kind::Constant: return e->isNull || e->value == 0;
    case Kind::Column: return e->column != Ex::kFound && q_.relations[e->relation]->block && isCount(q_.relations[e->relation]->block->select[e->column]);
    case Kind::Aggregate: return !e->distinct && (e->function == Function::Count || e->function == Function::CountRows);
    case Kind::Case: return isCount(e->b) && isCount(e->c);
    default: return false;
    }
  }
  static const char* nameOf(Grouping g) {
    switch (g) {
    case Grouping::Array: return "in an array";
    case Grouping::Shared: return "in an array that all workers share";
    case Grouping::Local: return "in an array for each worker";
    case Grouping::Partitioned: return "in a hash table, after all rows were divided by their keys";
    default: return "in a hash table";
    }
  }

  /// The last join, if the groups can be in its table: then there is one for each entry, and those who find it add to it.
  const Tree* fusible(const Joins& j, const Tree& t, const Exs& keys) {
    if (!t.probe) return nullptr;
    const auto setOf = [&](const Tree& tree) {
      uint64_t set = 0;
      for (uint64_t s = tree.set; s; s &= s - 1) set |= j.inner[static_cast<size_t>(std::countr_zero(s))]->bit();
      return set;
    };
    const uint64_t known = q_.determinedBy(*j.block, keys);
    for (const Tree* k = &t; k->probe; k = k->probe) {
      const Tree& b = *k->build;
      const uint64_t set = setOf(b);
      // The joins after it have to do without it.
      bool last = true;
      for (const Tree* later = &t; later != k; later = later->probe) {
        const auto connects = [&](const Edge& e, uint64_t x, uint64_t y) { return (x >> e.ra & y >> e.rb & 1) || (x >> e.rb & y >> e.ra & 1); };
        last &= !std::ranges::any_of(j.edges, [&](const Edge& e) {
          return connects(e, b.set, later->build->set) && !(e.equal && std::ranges::any_of(j.edges, [&](const Edge& o) { return o.equal == e.equal && connects(o, later->probe->set & ~b.set, later->build->set); }));
        });
      }
      if (!last || !isUnique(j, b, t.set & ~b.set) || b.multiplies || b.rows < kFewRows) continue;
      std::pmr::vector<const Ex*> others(arena_);
      bool fits = true;
      for (const Relation* r : j.others) {
        uint64_t uses = 0;
        for (const Ex* e : r->on) uses |= e->uses & ~r->bit();
        fits &= !(uses & set) || (!(uses & ~set) && (r->join != Join::Outer || r->single));
      }
      unsigned __int128 combinations = 1;
      for (const Ex* e : j.rest) {
        if (!(e->uses & set) || !(e->uses & ~set)) continue;
        const Ex *own = e->a, *other = e->b;
        if (isEquality(e) && own->uses & ~set) std::swap(own, other);
        fits &= isEquality(e) && !(own->uses & ~set) && !(other->uses & set) && canBeKey(own) && (!(own->uses & ~known) || std::ranges::contains(keys, own) || std::ranges::contains(keys, other));
        if (!fits) break;
        others.push_back(other);
        if (const uint32_t n = equalAs(own); n && n == equalAs(other) && std::ranges::any_of(others.begin(), others.end() - 1, [&](const Ex* o) { return equalAs(o) == n; })) continue;
        combinations = combinations >> 62 || widthOf(own, other) >> 62 ? static_cast<unsigned __int128>(1) << 63 : combinations * widthOf(own, other);
      }
      fits &= others.size() == 1 || !(combinations >> 62);
      for (const Ex* key : j.block->groupBy) fits &= !(key->uses & ~set) || std::ranges::contains(others, key);
      if (fits && !others.empty()) return k;
    }
    return nullptr;
  }

  Pipe* planGroups(Block& block) {
    Joins j = prepare(block);
    const Exs& keys = block.keys;
    const bool dropped = keys.size() < block.groupBy.size();
    const bool array = !dropped && fitArray(keys);
    Exs aggregates(arena_);
    const Ex* different = nullptr; // of which equal values count once
    const auto collect = [&](const Ex* e) { forEachAggregate(e, [&](const Ex* a) {
      if (!std::ranges::contains(aggregates, a)) aggregates.push_back(a);
      if (!a->distinct) return;
      if (different && different != a->a) throw SqlError("only one value can be counted without repetitions in a query");
      different = a->a;
    }); };
    for (const Ex* e : block.select) collect(e);
    for (const Ex* e : block.having) collect(e);
    for (const Sort& o : block.orderBy) collect(o.value);

    const bool canFuse = options_.fuse && !keys.empty() && !array && !different && std::ranges::all_of(aggregates, canBeInEntry);
    const Tree* t = noted(j, findOrder(j, canFuse ? &keys : nullptr));
    Pipe* groups = newPipe();
    if (const Tree* last = canFuse ? fusible(j, *t, keys) : nullptr) {
      Tree rest = *t;
      if (last == t) rest = *t->probe;
      else rest = *without(*t, last);
      Pipe* p = build(j, rest);
      Pipe* b = build(j, *last->build);
      settle(j, *b, true);
      settle(j, *p, true);
      if (!j.others.empty() || b->multiplies) throw std::logic_error("this join cannot have the groups");
      auto pairs = takePairs(j, p->relations(), b->relations());
      const auto implied = takeImplied(pairs);
      std::pmr::vector<ExprId> mine(arena_), theirs(arena_);
      for (const KeyPair& k : pairs) mine.push_back(value(*p, k.probe)), theirs.push_back(value(*b, k.build));
      const NodeId table = addTable(*b, theirs, pairs, Duplicates::Refuse, *p, p->rows, true);
      groups->node = plan_.add(GroupJoin{p->node, table, plan_.list(mine)});
      groups->rows = std::min(b->rows, t->rows), groups->perGroup = t->rows / std::max(groups->rows, 1.0);
      pairs.insert(pairs.end(), implied.begin(), implied.end());
      note("groups: in the entries of the join with {}, about {:.0f}", nameOf(*j.inner[static_cast<size_t>(std::countr_zero(last->build->roots))]), groups->rows);
      const Source entry{.kind = Source::Kind::Entry, .relations = b->relations(), .node = groups->node, .build = table, .inner = b};
      p->sources.push_back(entry);
      groups->sources.push_back(entry);
      groups->sources.push_back({.kind = Source::Kind::Groups, .relations = p->relations(), .node = groups->node, .inner = p, .pairs = keep(pairs)});
      groups->roots = b->roots, groups->groups = groups->node;
      return groups;
    }

    Pipe* p = build(j, *t);
    settle(j, *p, true);
    if (!j.others.empty()) throw SqlError("a join has no condition that connects it with the others");
    const uint64_t determined = dropped ? q_.determinedBy(block, keys) : 0;
    if (different) {
      Exs inner(keys, arena_);
      if (!std::ranges::contains(inner, different)) inner.push_back(different);
      Pipe* first = newPipe();
      first->rows = groupsOf(inner, p->rows);
      first->node = plan_.add(Aggregate{p->node, valuesOf(*p, inner), inHashTable(*p, inner, first->rows)});
      first->sources.push_back({.kind = Source::Kind::Groups, .relations = p->relations(), .node = first->node, .inner = p, .keys = keep(inner), .determined = determined});
      p = first;
    }
    groups->rows = groupsOf(keys, p->rows), groups->perGroup = p->rows / groups->rows;
    const Grouping grouping = dropped ? inHashTable(*p, keys, groups->rows) : chooseGrouping(*p, keys, aggregates, groups->rows, different != nullptr);
    groups->node = plan_.add(Aggregate{p->node, valuesOf(*p, keys), grouping, grouping == Grouping::Shared && readsFirst(mostCommon(keys, true))});
    if (isDirect(grouping)) groups->groups = groups->node;
    groups->sources.push_back({.kind = Source::Kind::Groups, .relations = p->relations(), .node = groups->node, .inner = p, .keys = keep(keys), .determined = determined, .second = different != nullptr});
    if (!keys.empty()) note("groups: {}, about {:.0f}{}", nameOf(grouping), groups->rows, dropped ? ", without keys that follow from others" : "");
    return groups;
  }
  /// The same joins without this one.
  const Tree* without(const Tree& t, const Tree* dropped) {
    if (&t == dropped) return t.probe;
    Tree other = t;
    other.probe = without(*t.probe, dropped);
    other.set &= ~dropped->build->set;
    return newTree(other);
  }
  template <class F>
  static void forEachAggregate(const Ex* e, F&& f) {
    if (!e->aggregates) return;
    if (e->kind == Kind::Aggregate) return f(e);
    for (const Ex* x : {e->a, e->b, e->c})
      if (x) forEachAggregate(x, f);
  }

  /// A GROUP BY over an outer join of which each group has one row of the left side: groups the right side before the
  /// join, and then there is nothing left to group.
  void groupEarly(Block& block) {
    Relation* r = nullptr;
    for (Relation* x : block.relations) {
      if (x->join != Join::Outer || x->single) continue;
      if (r) return;
      r = x;
    }
    if (!r || block.keys.empty() || r->block || std::ranges::any_of(block.where, [&](const Ex* e) { return e->uses & r->bit(); })) return;
    const On on = split(r->on, *r);
    if (on.pairs.empty() || on.onlyIf || !on.residual.empty() || q_.relations.size() == 64) return;
    for (const KeyPair& k : on.pairs)
      if (!canBeKey(k.build) || k.build->type != k.probe->type) return;
    const uint64_t known = q_.determinedBy(block, block.keys);
    for (const Relation* x : block.relations)
      if (x != r && (x->join == Join::Inner ? !(known & x->bit()) : std::ranges::any_of(x->on, [&](const Ex* e) { return e->uses & r->bit(); }))) return;
    Exs aggregates(arena_);
    bool fits = true;
    const auto look = [&](const Ex* e) { forEachAggregate(e, [&](const Ex* a) {
      fits &= !a->distinct && (a->function == Function::CountRows || a->a->uses == r->bit());
      if (!std::ranges::contains(aggregates, a)) aggregates.push_back(a);
    }); };
    const auto forEachResult = [&](auto&& f) {
      for (const Ex*& e : block.select) f(e);
      for (const Ex*& e : block.having) f(e);
      for (Sort& o : block.orderBy) f(o.value);
    };
    forEachResult([&](const Ex*& e) { look(e), fits &= e->aggregates || !(e->uses & r->bit()); });
    for (const Ex* k : block.groupBy) fits &= !(k->uses & r->bit());
    if (!fits || aggregates.empty()) return;

    Block* groups = new (arena_->allocate(sizeof(Block), alignof(Block))) Block(arena_);
    groups->groups = true;
    groups->relations.push_back(r), groups->ids = r->bit();
    groups->where = on.inside;
    for (const KeyPair& k : on.pairs)
      if (!std::ranges::contains(groups->keys, k.build)) groups->keys.push_back(k.build);
    groups->groupBy = groups->select = groups->keys;
    groups->select.insert(groups->select.end(), aggregates.begin(), aggregates.end());
    groups->names.resize(groups->select.size());
    std::erase(block.relations, r);
    r->join = Join::Inner, r->on.clear();
    Relation* joined = q_.addRelation(&block);
    joined->name = r->name, joined->join = Join::Outer, joined->single = true, joined->block = groups;
    const auto columnOf = [&](const Ex* e) {
      const auto at = static_cast<uint32_t>(std::ranges::find(groups->select, e) - groups->select.begin());
      return x_.column(joined->id, at, e->type, true, e->lo, e->hi);
    };
    for (const KeyPair& k : on.pairs) joined->on.push_back(x_.binary(BinaryOp::Equal, k.probe, columnOf(k.build)));
    forEachResult([&](const Ex*& e) {
      e = x_.replace(e, [&](const Ex* a) -> const Ex* {
        if (a->kind != Kind::Aggregate) return nullptr;
        const Ex* c = columnOf(a);
        if (a->function != Function::Count && a->function != Function::CountRows) return c;
        return x_.choose(x_.unary(UnaryOp::IsNull, c), x_.constant(a->type, a->function == Function::CountRows), c);
      });
    });
    block.where.insert(block.where.end(), block.having.begin(), block.having.end());
    block.unique = block.keys; // as before
    block.having.clear(), block.groupBy.clear(), block.keys.clear(), block.groups = false;
    note("{}: grouped before the outer join", nameOf(*r));
  }

  template <class F>
  static void forEachScalar(const Ex* e, F&& f) {
    if (e->kind == Kind::Scalar) return f(e);
    for (const Ex* x : {e->a, e->b, e->c})
      if (x) forEachScalar(x, f);
  }
  /// Whether aggregates of all rows of `other` can be made of the groups of `block`, because these are the same rows.
  bool hasSameRows(const Block& block, const Block& other, Names& names) {
    if (!other.groups || !other.keys.empty() || !other.groupBy.empty() || !other.having.empty() || other.distinct || other.limit != UINT64_MAX || other.offset || other.relations.size() != block.relations.size() || other.where.size() != block.where.size()) return false;
    bool fits = true;
    forEachAggregate(other.select[0], [&](const Ex* a) { fits &= !a->distinct; });
    for (const Relation* x : other.relations) {
      const auto same = std::ranges::find_if(block.relations, [&](const Relation* y) {
        return x->table == y->table && x->block == y->block && x->join == y->join && x->single == y->single && x->on.size() == y->on.size() && !std::ranges::contains(names, y, [](const auto& n) { return n.second; });
      });
      if (same == block.relations.end()) return false;
      names.push_back({x, *same});
    }
    const auto areSame = [&](const Exs& a, const Exs& b) {
      Exs mine(arena_);
      for (const Ex* e : a) mine.push_back(renamed(e, names));
      const auto contains = [](const Exs& all, const Exs& some) { return std::ranges::all_of(some, [&](const Ex* e) { return std::ranges::contains(all, e); }); };
      return contains(mine, b) && contains(b, mine);
    };
    for (const auto& [x, y] : names) fits &= areSame(x->on, y->on);
    return fits && areSame(other.where, block.where);
  }
  /// Groups that are compared with a total of the same rows, which is a subquery with the same joins: it becomes a total of
  /// the groups, and nothing is joined twice.
  void shareGroups(Block& block) {
    std::pmr::vector<std::pair<const Ex*, const Ex*>> totals(arena_); // as they were and will be
    const auto forEachResult = [&](auto&& f) {
      for (const Ex*& e : block.select) f(e);
      for (const Ex*& e : block.having) f(e);
      for (Sort& o : block.orderBy) f(o.value);
    };
    std::pmr::vector<Names> names(arena_);
    forEachResult([&](const Ex*& e) { forEachScalar(e, [&](const Ex* scalar) {
      Names n(arena_);
      if (std::ranges::contains(totals, scalar, [](const auto& t) { return t.first; }) || !hasSameRows(block, *scalar->block, n)) return;
      totals.push_back({scalar, nullptr}), names.push_back(std::move(n));
    }); });
    if (totals.empty() || block.keys.empty() || q_.relations.size() + totals.size() >= 64) return;

    const auto newBlock = [&] { return new (arena_->allocate(sizeof(Block), alignof(Block))) Block(arena_); };
    Block* groups = newBlock();
    groups->groups = true;
    groups->relations.swap(block.relations), groups->ids = std::exchange(block.ids, 0);
    groups->where.swap(block.where), groups->groupBy.swap(block.groupBy), groups->keys.swap(block.keys);
    const auto columnOf = [&](const Relation* r, const Ex* e) {
      const auto at = static_cast<uint32_t>(std::ranges::find(groups->select, e) - groups->select.begin());
      if (at == groups->select.size()) groups->select.push_back(e), groups->names.push_back("");
      return x_.column(r->id, at, e->type, e->nullable, e->lo, e->hi);
    };
    const auto addGroups = [&](Block& to) {
      Relation* r = q_.addRelation(&to);
      r->name = "groups", r->block = groups;
      return r;
    };
    const Relation* own = addGroups(block);
    block.unique.clear();
    for (const Ex* k : groups->keys) block.unique.push_back(columnOf(own, k));
    for (size_t i = 0; i < totals.size(); ++i) {
      Block* total = newBlock();
      total->groups = true;
      const Relation* r = addGroups(*total);
      const auto sum = [&](Function f, const Ex* value) { return x_.aggregate(Function::Sum, columnOf(r, x_.aggregate(f, value, false)), false); };
      total->names.push_back("");
      total->select.push_back(x_.replace(renamed(totals[i].first->block->select[0], names[i]), [&](const Ex* a) -> const Ex* {
        if (a->kind != Kind::Aggregate) return nullptr;
        switch (a->function) {
        case Function::CountRows:
        case Function::Count: {
          const Ex* all = sum(a->function, a->a);
          return x_.choose(x_.unary(UnaryOp::IsNull, all), x_.constant(a->type, 0), all);
        }
        case Function::Average: return x_.binary(BinaryOp::Div, x_.toDouble(sum(Function::Sum, a->a)), x_.toDouble(sum(Function::Count, a->a)));
        default: return x_.aggregate(a->function, columnOf(r, a), false);
        }
      }));
      totals[i].second = x_.scalar(total);
    }
    forEachResult([&](const Ex*& e) {
      e = x_.replace(e, [&](const Ex* part) -> const Ex* {
        if (const auto t = std::ranges::find(totals, part, [](const auto& t) { return t.first; }); t != totals.end()) return t->second;
        if (part->kind == Kind::Aggregate || part->kind == Kind::Column || (part->uses && !part->aggregates && std::ranges::contains(groups->groupBy, part))) return columnOf(own, part);
        return nullptr;
      });
    });
    block.where.swap(block.having);
    block.groups = false;
    note("the total of all groups is made of these");
  }

  // ---- Blocks ---------------------------------------------------------------------------------------

  /// The rows of a block. If it is the whole query, they end in a node that can be the result, with a TopK in top_ if they
  /// have an order.
  Pipe* planBlock(Block& block, bool isResult) {
    if (!isResult)
      for (const auto& [known, pipe] : finished_)
        if (known == &block && !pipe->scalar) return newPipe(*pipe);
    Pipe* p;
    if (block.groups && options_.shareReads) shareGroups(block);
    if (block.groups && options_.groupEarly) groupEarly(block);
    if (block.groups) {
      p = planGroups(block);
      if (!block.having.empty()) p->rows *= selectivity(block.having, p->perGroup), filter(*p, block.having);
    } else {
      Joins j = prepare(block);
      p = build(j, *chooseOrder(j));
      settle(j, *p, true);
      if (!j.others.empty() || !j.rest.empty()) throw SqlError("a join has no condition that connects it with the others");
    }
    if (block.distinct) {
      Exs keys(arena_);
      for (const Ex* e : block.select)
        if (!std::ranges::contains(keys, e) && (e->uses || e->aggregates)) keys.push_back(e);
      if (keys.empty()) keys.push_back(x_.constant(typeOf<Dec<0>>(), 0));
      Pipe* groups = newPipe();
      groups->rows = groupsOf(keys, p->rows);
      groups->node = plan_.add(Aggregate{p->node, valuesOf(*p, keys), fitArray(keys) ? Grouping::Array : inHashTable(*p, keys, groups->rows)});
      groups->sources.push_back({.kind = Source::Kind::Groups, .relations = ~uint64_t{0}, .node = groups->node, .inner = p, .keys = keep(keys)});
      p = groups;
    }
    const bool sorts = (isResult && !block.orderBy.empty()) || block.limit != UINT64_MAX || block.offset;
    if (isResult || sorts) {
      std::pmr::vector<SortKey> order(arena_);
      const auto take = [&](Pipe& from) { // false if something is not a column of the last node
        order.clear();
        for (const Sort& o : block.orderBy) {
          const auto c = ownColumn(from, o.value);
          if (!c) return false;
          order.push_back({*c, o.descending, o.nullsFirst});
        }
        return !isResult || std::ranges::all_of(block.select, [&](const Ex* e) { return ownColumn(from, e).has_value(); });
      };
      const bool ends = !std::holds_alternative<Filter>(plan_.nodes[p->node.index]) && !std::holds_alternative<Scan>(plan_.nodes[p->node.index]) && !std::holds_alternative<HashProbe>(plan_.nodes[p->node.index]) && !std::holds_alternative<TopK>(plan_.nodes[p->node.index]);
      if (!ends || !take(*p)) {
        p = materialize(*p);
        if (!take(*p)) throw SqlError("the result has a value that cannot be kept");
      }
      if (sorts) {
        const NodeId top = plan_.add(TopK{p->node, plan_.list(order), block.limit == UINT64_MAX ? TopK::kAll : block.limit, block.offset});
        if (isResult) top_ = top;
        else p = newPipe(*p), p->node = top, p->rows = std::min(p->rows, static_cast<double>(block.limit));
      }
    }
    if (!isResult && !block.isPlain()) finished_.push_back({&block, newPipe(*p)});
    return p;
  }

  Query& q_;
  Expressions& x_;
  const PlannerOptions& options_;
  Plan& plan_;
  std::pmr::memory_resource* arena_;
  std::pmr::vector<std::pair<const Ex*, List<uint8_t>>> lists_; // maps that are in the plan
  std::pmr::vector<std::pair<const Ex*, uint32_t>> patterns_;
  std::pmr::vector<std::pair<const Block*, Pipe*>> finished_; // several relations can have the rows of one block
  struct Table {
    NodeId build;
    TableSize size;
    uint64_t relations; // that the first key is from
  };
  std::pmr::vector<Table> tables_;
  std::pmr::vector<std::pair<const Ex*, uint32_t>> equal_; // columns that are equal, with numbers for each such set
  double filtered_ = 0, kept_ = 0; // rows of the tables with filters, before and after
  uint64_t widened_ = 0;          // relations of which the code knows larger ranges, because it has other columns in their place
  double perGroup_ = 1;           // how many rows of a group sums are estimated for
  std::vector<double> estimated_; // rows of each relation before its filters
  NodeId top_;
};
} // namespace

Strategy planQuery(Query& query, const PlannerOptions& options, Plan& plan) { return Planner(query, options, plan).run(); }

} // namespace umb::sql
