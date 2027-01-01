#include "sql/planner.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <format>

namespace umb::sql {

using namespace plan;
using Kind = Ex::Kind;
using TypeKind = Type::Kind;
using Exs = std::pmr::vector<const Ex*>;

namespace {

constexpr uint64_t kMaxGroupsInArray = 1 << 14; // each worker has an array
constexpr double kFewRows = 1000;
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
};
/// A pipeline that is not finished.
struct Pipe {
  explicit Pipe(std::pmr::memory_resource* arena) : sources(arena) {}
  NodeId node;
  std::pmr::vector<Source> sources;
  double rows = 0;         // estimated
  uint32_t root = UINT32_MAX; // the relation whose rows these are, if a join adds no others
  bool multiplies = false; // a join finds several partners
  bool scalar = false;     // there is one row, which another pipeline takes as parameters
  uint64_t relations() const {
    uint64_t all = 0;
    for (const Source& s : sources) all |= s.relations;
    return all;
  }
};

double log2of(double x) { return std::log2(std::max(x, 2.0)); }
bool isDouble(const Ex* e) { return e->type.kind == TypeKind::Double; }
/// How many values there can be, or 0 if they do not fit 64 bits.
unsigned __int128 widthOf(const Ex* a, const Ex* b) {
  return static_cast<unsigned __int128>(static_cast<__int128>(std::max(a->hi, b->hi)) - std::min(a->lo, b->lo)) + 2; // also null
}

class Planner {
public:
  Planner(Query& query, const PlannerOptions& options, Plan& plan)
      : q_(query), x_(query.expressions), options_(options), plan_(plan), arena_(query.arena), lists_(arena_), patterns_(arena_), finished_(arena_) {}

  void run() {
    Pipe* p = planBlock(*q_.root, true);
    std::pmr::vector<ColumnId> columns(arena_);
    for (const Ex* e : q_.root->select) columns.push_back(*ownColumn(*p, e));
    plan_.output = plan_.add(Output{top_.index != UINT32_MAX ? top_ : p->node, plan_.list(columns)});
  }

private:
  template <class... A>
  void note(std::format_string<A...> text, A&&... args) const {
    if (options_.notes) options_.notes->push_back(std::format(text, std::forward<A>(args)...));
  }
  std::string nameOf(const Relation& r) const { return r.name.empty() ? std::format("subquery {}", r.id) : std::string(r.name); }
  Pipe* newPipe(const Pipe& p) { return new (arena_->allocate(sizeof(Pipe), alignof(Pipe))) Pipe(p); }
  Pipe* newPipe() { return new (arena_->allocate(sizeof(Pipe), alignof(Pipe))) Pipe(arena_); }
  template <class T>
  std::span<const T> keep(const std::pmr::vector<T>& v) {
    T* to = static_cast<T*>(arena_->allocate(v.size() * sizeof(T) + 1, alignof(T)));
    std::ranges::copy(v, to);
    return {to, v.size()};
  }

  // ---- Values ---------------------------------------------------------------------------------------

  Value of(ExprId id) { return {&plan_, id}; }
  ExprId constant(const Ex* e) { return plan_.add(Expr(Constant{e->type, {static_cast<uint64_t>(e->value)}, e->isNull})); }
  ExprId refer(ColumnId c, const Pipe& p) {
    return p.scalar ? plan_.add(Expr(Scalar{c})) : plan_.add(Expr(ColumnRef{c}));
  }

  /// Whether the value is null if all columns are that it uses.
  static bool isStrict(const Ex* e) {
    switch (e->kind) {
    case Kind::Column: return true;
    case Kind::Binary: return e->binary < BinaryOp::And && (isStrict(e->a) || isStrict(e->b));
    case Kind::Unary: return e->unary != UnaryOp::IsNull && isStrict(e->a);
    case Kind::Map:
    case Kind::Test: return isStrict(e->a);
    default: return false;
    }
  }

  /// The value in the rows of this pipeline. What it needs is added to the nodes before it, so nothing else is kept.
  ExprId value(Pipe& p, const Ex* e) {
    if (e->kind == Kind::Constant) return constant(e);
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
          if (e->uses & ~s.relations || e->aggregates) break;
          if (s.mark != UINT32_MAX) {
            if (e->kind == Kind::Column) return refer(plan_.add(plan::Column{s.node, Found{}}), p);
            break;
          }
          if (s.optional && !isStrict(e)) break;
          for (const KeyPair& k : s.pairs) // it is at hand already
            if (k.build == e && k.probe->lo >= e->lo && k.probe->hi <= e->hi) return value(p, k.probe);
          return refer(plan_.add(plan::Column{s.node, FromEntry{plan_.add(plan::Column{s.build, Computed{value(*s.inner, e)}})}}), p);
        case Source::Kind::Rows:
          if (e->uses & ~s.relations) break;
          return refer(plan_.add(plan::Column{s.node, Computed{value(*s.inner, e)}}), p);
        case Source::Kind::Groups: return ofGroup(p, s, e);
        }
      }
    return fromOperands(e, [&](const Ex* operand) { return value(p, operand); });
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
    default: return constant(e);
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
        if (counts && s.keys.empty()) return (of(refer(all, p)).isNull().choose(of(constant(x_.constant(e->type, 0))), of(refer(all, p)))).id();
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
    if (!predicates.empty()) p.node = plan_.add(Filter{p.node, plan_.list(predicates)});
  }
  void filter(Pipe& p, ExprId condition) { p.node = plan_.add(Filter{p.node, plan_.list(std::span(&condition, 1))}); }

  /// Keeps all rows and continues with them.
  Pipe* materialize(Pipe& p) {
    Pipe* next = newPipe();
    next->node = plan_.add(Collect{p.node});
    next->rows = p.rows, next->root = p.root, next->multiplies = p.multiplies;
    next->sources.push_back({.kind = Source::Kind::Rows, .relations = p.relations(), .node = next->node, .inner = &p});
    return next;
  }

  List<ExprId> valuesOf(Pipe& p, std::span<const Ex* const> all) {
    std::pmr::vector<ExprId> ids(arena_);
    for (const Ex* e : all) ids.push_back(value(p, e));
    return plan_.list(ids);
  }

  /// Takes as many pairs as fit a key. The others stay in `pairs` behind them, and it returns how many it took.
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
    std::pmr::vector<KeyPair> rest(arena_);
    const size_t n = choosePairs(pairs);
    if (!pairs.empty() && n < pairs.size()) {
      if (join != Join::Inner && n < pairs.size()) throw SqlError("the keys of a join are not supported");
      rest.assign(pairs.begin() + static_cast<std::ptrdiff_t>(n), pairs.end());
      pairs.erase(pairs.begin() + static_cast<std::ptrdiff_t>(n), pairs.end());
    }
    const bool unique = single || isUnique(*b, pairs);
    if (b->multiplies) b = materialize(*b);
    std::pmr::vector<ExprId> mine(arena_), theirs(arena_);
    for (const KeyPair& k : pairs) mine.push_back(value(p, k.probe)), theirs.push_back(value(*b, k.build));
    if (pairs.empty()) mine.push_back(constant(x_.constant(typeOf<Dec<0>>(), 0))), theirs.push_back(mine[0]);
    if (onlyIf) mine[0] = of(value(p, onlyIf)).choose(of(mine[0]), of(constant(x_.null(pairs.empty() ? typeOf<Dec<0>>() : pairs[0].probe->type)))).id();
    const NodeId build = plan_.add(HashBuild{b->node, plan_.list(theirs), unique ? Duplicates::Refuse : passesOn ? Duplicates::Keep : Duplicates::Drop});
    p.node = plan_.add(HashProbe{p.node, build, plan_.list(mine), join});
    if (passesOn || join == Join::Mark)
      p.sources.push_back({.kind = Source::Kind::Entry, .relations = b->relations(), .node = p.node, .build = build, .inner = b, .optional = join == Join::Outer, .pairs = join == Join::Inner ? keep(pairs) : std::span<const KeyPair>()});
    if (passesOn && !unique) p.multiplies = true;
    for (const KeyPair& k : rest) filter(p, std::array{x_.binary(BinaryOp::Equal, k.probe, k.build)});
  }

  // ---- What can be known ----------------------------------------------------------------------------

  /// Whether each row of the pipeline has other values for these keys.
  bool isUnique(const Pipe& b, std::span<const KeyPair> pairs) {
    if (b.multiplies || b.root == UINT32_MAX) return false;
    bool unique = false;
    q_.forEachUnique(*q_.relations[b.root], [&](std::span<const Ex* const> columns) {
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

  double selectivity(const Ex* e) {
    switch (e->kind) {
    case Kind::Constant: return e->isNull || !e->value ? 0 : 1;
    case Kind::Unary:
      if (e->unary == UnaryOp::Not) return 1 - selectivity(e->a);
      return e->unary == UnaryOp::IsNull ? .05 : .3;
    case Kind::Map: {
      size_t ones = 0;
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
    case BinaryOp::Equal: return 1 / std::max(distinct(a), distinct(b));
    case BinaryOp::NotEqual: return 1 - 1 / std::max(distinct(a), distinct(b));
    default: break;
    }
    if (isDouble(a) || (a->kind != Kind::Constant && b->kind != Kind::Constant)) return .4;
    const Ex *k = a->kind == Kind::Constant ? a : b, *v = k == a ? b : a;
    const double width = static_cast<double>(v->hi) - static_cast<double>(v->lo) + 1;
    double below = (static_cast<double>(k->value) - static_cast<double>(v->lo) + ((e->binary == BinaryOp::LessEqual) == (k == b))) / width;
    below = std::clamp(below, 0.0, 1.0);
    return k == b ? below : 1 - below;
  }
  /// Of all these at once. Two bounds of one value are an interval.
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
            if (other > 0) all = all / other * std::max(s + other - 1, 1 / std::max(distinct(v), 1e3)), paired = true;
          }
      if (!paired) all *= s;
    }
    return std::max(all, 1e-9);
  }
  static const Ex* boundedBy(const Ex* e) {
    if (e->kind != Kind::Binary || (e->binary != BinaryOp::Less && e->binary != BinaryOp::LessEqual)) return nullptr;
    return e->b->kind == Kind::Constant ? e->a : e->a->kind == Kind::Constant ? e->b : nullptr;
  }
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
    uint32_t root = 0;
    bool multiplies = false;
  };
  struct Edge {
    const Ex* condition;
    const Ex *a, *b;
    uint32_t ra, rb; // positions in `inner`
  };
  /// What is known about a block while it is planned.
  struct Joins {
    explicit Joins(std::pmr::memory_resource* arena) : inner(arena), others(arena), leaves(arena), edges(arena), rest(arena), uniques(arena) {}
    Block* block = nullptr;
    std::pmr::vector<Relation*> inner, others;
    std::pmr::vector<Pipe*> leaves; // of `inner`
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
      for (uint32_t i = 0; i < inner.size(); ++i) set |= uint32_t{(relations & inner[i]->bit()) != 0} << i;
      return set;
    }
  };

  const Tree* leafTree(const Joins& j, uint32_t i) {
    Tree t{.set = uint64_t{1} << i, .rows = j.leaves[i]->rows, .root = i, .multiplies = j.leaves[i]->multiplies};
    return newTree(t);
  }
  const Tree* newTree(const Tree& t) { return new (arena_->allocate(sizeof(Tree), alignof(Tree))) Tree(t); }

  /// How many of all combinations of two relations fit together.
  double matching(const Joins& j, uint32_t x, uint32_t y) {
    double all = 1;
    for (const Edge& e : j.edges)
      if ((e.ra == x && e.rb == y) || (e.ra == y && e.rb == x)) all /= std::max(distinct(e.a), distinct(e.b));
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
    if (build.multiplies) return false;
    return std::ranges::any_of(j.uniques, [&](const Joins::Unique& u) {
      if (u.relation != build.root) return false;
      for (uint32_t i = 0; i < u.count; ++i)
        if (!(u.partners[i] & probe)) return false;
      return true;
    });
  }
  Tree join(const Joins& j, const Tree& p, const Tree& b, double rows) const {
    Tree t{.set = p.set | b.set, .rows = rows, .probe = &p, .build = &b, .root = p.root, .multiplies = p.multiplies};
    const bool unique = isUnique(j, b, p.set);
    t.multiplies |= !unique;
    // Nanoseconds, more or less. Large tables do not fit the caches.
    const double size = log2of(b.rows);
    const double probing = size < 14 ? 1.5 : size < 18 ? 3 : 6, building = size < 14 ? 4 : size < 18 ? 8 : 14;
    t.cost = p.cost + b.cost + b.rows * building + p.rows * probing + rows * (unique ? 1 : 4);
    if (b.multiplies) t.cost += b.rows * 6;
    return t;
  }

  double joinedRows(const Joins& j, const Tree& x, const Tree& y) {
    double rows = x.rows * y.rows;
    for (uint64_t s = x.set; s; s &= s - 1) {
      const auto i = static_cast<uint32_t>(std::countr_zero(s));
      for (uint64_t t = j.neighbors[i] & y.set; t; t &= t - 1) rows *= matching(j, i, static_cast<uint32_t>(std::countr_zero(t)));
    }
    return std::max(rows, 1e-3);
  }

  /// All ways to put connected sets of relations together (Moerkotte and Neumann, "Analysis of Two Existing and One New
  /// Dynamic Programming Algorithm for the Generation of Optimal Bushy Join Trees without Cross Products").
  class Search {
  public:
    Search(Planner& planner, const Joins& j) : planner_(planner), j_(j), n_(static_cast<uint32_t>(j.inner.size())), best_(size_t{1} << n_, nullptr, planner.arena_) {}
    const Tree* run() {
      for (uint32_t i = 0; i < n_; ++i) best_[1u << i] = planner_.leafTree(j_, i);
      for (uint32_t i = n_; i-- > 0;) {
        const uint32_t one = 1u << i;
        complements(one);
        grow(one, (one << 1) - 1);
      }
      return best_.back();
    }

  private:
    uint32_t neighbors(uint32_t set) const {
      uint32_t all = 0;
      for (uint32_t s = set; s; s &= s - 1) all |= j_.neighbors[static_cast<size_t>(std::countr_zero(s))];
      return all & ~set;
    }
    void grow(uint32_t set, uint32_t excluded) {
      const uint32_t near = neighbors(set) & ~excluded;
      for (uint32_t s = near & -near; s; s = (s - near) & near) complements(set | s);
      for (uint32_t s = near & -near; s; s = (s - near) & near) grow(set | s, excluded | near);
    }
    void complements(uint32_t set) {
      const uint32_t excluded = set | ((set & -set) * 2 - 1);
      const uint32_t near = neighbors(set) & ~excluded;
      for (uint32_t s = near; s;) {
        const uint32_t v = std::bit_floor(s);
        s ^= v;
        consider(set, v);
        growComplement(set, v, excluded | (near & (v * 2 - 1)));
      }
    }
    void growComplement(uint32_t set, uint32_t other, uint32_t excluded) {
      const uint32_t near = neighbors(other) & ~excluded;
      for (uint32_t s = near & -near; s; s = (s - near) & near)
        if (best_[other | s]) consider(set, other | s);
      for (uint32_t s = near & -near; s; s = (s - near) & near) growComplement(set, other | s, excluded | near);
    }
    void consider(uint32_t a, uint32_t b) {
      const Tree &x = *best_[a], &y = *best_[b];
      const Tree*& best = best_[a | b];
      const double rows = best ? best->rows : planner_.joinedRows(j_, x, y);
      for (const Tree& t : {planner_.join(j_, x, y, rows), planner_.join(j_, y, x, rows)})
        if (!best || t.cost < best->cost) best = planner_.newTree(t);
    }
    Planner& planner_;
    const Joins& j_;
    const uint32_t n_;
    std::pmr::vector<const Tree*> best_;
  };

  const Tree* chooseOrder(Joins& j) {
    const auto n = static_cast<uint32_t>(j.inner.size());
    if (n == 1) return leafTree(j, 0);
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
    if (options_.searchOrder && n <= kMaxSearched) return Search(*this, j).run();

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

  /// The rows of a relation that pass these conditions, which are about nothing else.
  Pipe* leaf(const Relation& r, std::span<const Ex* const> conditions) {
    Pipe* p;
    if (r.block) {
      Pipe* inner = planBlock(*r.block, false);
      p = newPipe();
      p->node = inner->node, p->rows = inner->rows;
      p->sources.push_back({.kind = Source::Kind::Block, .relations = r.bit(), .node = {}, .inner = inner, .block = r.block});
    } else {
      p = newPipe();
      p->node = plan_.add(Scan{r.table});
      p->rows = static_cast<double>(q_.tables[r.table].table()->rows());
      p->sources.push_back({.kind = Source::Kind::Table, .relations = r.bit(), .node = p->node});
    }
    if (estimated_.size() <= r.id) estimated_.resize(q_.relations.size());
    estimated_[r.id] = p->rows;
    p->root = r.id;
    if (!conditions.empty()) {
      p->rows *= selectivity(conditions);
      filter(*p, conditions);
    }
    return p;
  }

  /// Splits conditions into those about one relation and others.
  Joins prepare(Block& block) {
    Joins j(arena_);
    j.block = &block;
    for (Relation* r : block.relations) (r->join == Join::Inner ? j.inner : j.others).push_back(r);
    if (j.inner.empty()) throw SqlError("a query needs a table");
    if (j.inner.size() > 32) throw SqlError("a query can only join 32 tables");
    Exs local(arena_);
    std::pmr::vector<const Ex*> rest(arena_);
    for (size_t i = 0; i < j.inner.size(); ++i) {
      local.clear();
      for (const Ex* e : block.where)
        if (e->uses == j.inner[i]->bit() || (!e->uses && i == 0)) local.push_back(e);
      j.leaves.push_back(leaf(*j.inner[i], local));
    }
    for (const Ex* e : block.where) {
      if (!e->uses || (std::has_single_bit(e->uses) && j.of(e->uses))) continue;
      j.rest.push_back(e);
      if (!isEquality(e) || !std::has_single_bit(e->a->uses) || !std::has_single_bit(e->b->uses) || e->a->uses == e->b->uses) continue;
      const uint32_t a = j.of(e->a->uses), b = j.of(e->b->uses);
      if (a && b) j.edges.push_back({e, e->a, e->b, static_cast<uint32_t>(std::countr_zero(a)), static_cast<uint32_t>(std::countr_zero(b))});
    }
    for (Pipe* p : j.leaves) settle(j, *p);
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
    if (!t.probe) return j.leaves[t.root];
    Pipe* p = build(j, *t.probe);
    Pipe* b = build(j, *t.build);
    probe(*p, b, takePairs(j, p->relations(), b->relations()), Join::Inner);
    p->rows = t.rows;
    settle(j, *p);
    return p;
  }

  /// Applies all conditions and other joins for which everything is there.
  void settle(Joins& j, Pipe& p) {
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
          return !(uses & ~here) && (r->join == Join::Semi || r->join == Join::Anti) == drops;
        });
        if (r == j.others.end()) continue;
        Relation* next = *r;
        j.others.erase(r);
        attach(p, *next);
        again = true;
        break;
      }
    }
  }

  /// A join of another kind.
  void attach(Pipe& p, Relation& r) {
    Exs inside(arena_), residual(arena_);
    std::pmr::vector<KeyPair> pairs(arena_);
    const Ex* onlyIf = nullptr;
    for (const Ex* e : r.on) {
      if (!(e->uses & ~r.bit())) {
        inside.push_back(e);
      } else if (!(e->uses & r.bit())) {
        onlyIf = onlyIf ? x_.both(onlyIf, e) : e;
      } else if (isEquality(e) && e->a->uses == r.bit() && !(e->b->uses & r.bit())) {
        pairs.push_back({e->b, e->a});
      } else if (isEquality(e) && e->b->uses == r.bit() && !(e->a->uses & r.bit())) {
        pairs.push_back({e->a, e->b});
      } else {
        residual.push_back(e);
      }
    }
    Pipe* b = leaf(r, inside);
    const double before = p.rows;
    double partners = b->rows; // for a row
    for (const KeyPair& k : pairs) partners /= std::max(distinct(k.probe), distinct(k.build));
    const double found = std::clamp(partners, 0.01, 1.0);
    if (r.join == Join::Semi) p.rows *= found;
    if (r.join == Join::Anti) p.rows *= std::max(1 - found, .1);
    if (r.join == Join::Outer) p.rows *= std::max(partners, 1.0);
    if (!residual.empty()) return attachWith(p, *b, r, pairs, residual, onlyIf);
    if (r.join == Join::Semi && !onlyIf && !pairs.empty() && before * 4 < b->rows && isUnique(p, swapped(pairs)) && std::ranges::all_of(pairs, [](const KeyPair& k) { return canBeKey(k.probe); }) && choosePairs(pairs) == pairs.size()) {
      note("{}: finds the few rows that it needs in the rows before it", nameOf(r));
      return keepFound(p, *b, pairs);
    }
    probe(p, b, std::move(pairs), r.join, r.single, onlyIf);
    if (r.join == Join::Mark) p.sources.back().mark = r.id, p.sources.back().relations = r.bit();
  }
  std::pmr::vector<KeyPair> swapped(const std::pmr::vector<KeyPair>& pairs) {
    std::pmr::vector<KeyPair> all(arena_);
    for (const KeyPair& k : pairs) all.push_back({k.build, k.probe});
    return all;
  }

  /// A semi join the other way around: the rows of `p` are the table, and `b` marks those that it finds.
  void keepFound(Pipe& p, Pipe& b, std::span<const KeyPair> pairs) {
    Pipe* before = newPipe(p);
    std::pmr::vector<ExprId> mine(arena_), theirs(arena_);
    for (const KeyPair& k : pairs) mine.push_back(value(*before, k.probe)), theirs.push_back(value(b, k.build));
    const NodeId build = plan_.add(HashBuild{before->node, plan_.list(mine), Duplicates::Refuse});
    p.node = plan_.add(GroupJoin{b.node, build, plan_.list(theirs)});
    p.sources.clear();
    p.sources.push_back({.kind = Source::Kind::Entry, .relations = before->relations(), .node = p.node, .build = build, .inner = before});
  }

  /// With a condition that compares a value of the relation with one of the other side. Its smallest and its largest value
  /// for each key tell whether there is a partner.
  void attachWith(Pipe& p, Pipe& b, const Relation& r, std::pmr::vector<KeyPair>& pairs, const Exs& residual, const Ex* onlyIf) {
    const Ex* e = residual[0];
    const bool swaps = e->kind == Kind::Binary && e->b->uses == r.bit();
    const Ex *own = swaps ? e->b : e->a, *other = swaps ? e->a : e->b;
    if (r.join == Join::Outer || residual.size() > 1 || pairs.empty() || e->kind != Kind::Binary || e->binary < BinaryOp::Less || e->binary == BinaryOp::Equal || e->binary >= BinaryOp::And || own->uses != r.bit() || other->uses & r.bit() || !canBeKey(own))
      throw SqlError("a subquery refers to the query around it in a way that is not supported");
    Exs keys(arena_);
    for (const KeyPair& k : pairs) keys.push_back(k.build);
    Pipe* groups = newPipe();
    groups->rows = groupsOf(keys, b.rows), groups->root = r.id;
    groups->node = plan_.add(Aggregate{b.node, valuesOf(b, keys), Grouping::Hash});
    groups->sources.push_back({.kind = Source::Kind::Groups, .relations = r.bit(), .node = groups->node, .inner = &b, .keys = keep(keys)});
    const Ex *least = x_.aggregate(Function::Min, own, false), *most = x_.aggregate(Function::Max, own, false);

    std::pmr::vector<ExprId> mine(arena_), theirs(arena_);
    for (const KeyPair& k : pairs) mine.push_back(value(p, k.probe)), theirs.push_back(value(*groups, k.build));
    if (onlyIf) mine[0] = of(value(p, onlyIf)).choose(of(mine[0]), of(constant(x_.null(pairs[0].probe->type)))).id();
    const Value with = of(value(p, other));
    const NodeId build = plan_.add(HashBuild{groups->node, plan_.list(theirs), Duplicates::Refuse});
    p.node = plan_.add(HashProbe{p.node, build, plan_.list(mine), r.join == Join::Semi ? Join::Inner : Join::Outer});
    const auto kept = [&](const Ex* aggregate) { return of(plan_.add(Expr(ColumnRef{plan_.add(plan::Column{p.node, FromEntry{plan_.add(plan::Column{build, Computed{value(*groups, aggregate)}})}})}))); };
    const auto holds = [&](const Ex* bound) { return swaps ? with.with(e->binary, kept(bound)) : kept(bound).with(e->binary, with); };
    // x < y for some x if it is for the smallest one, and y < x if it is for the largest one.
    const Value found = e->binary == BinaryOp::NotEqual ? holds(least) || holds(most) : holds(swaps ? most : least);
    const Value yes = of(constant(x_.constant(typeOf<bool>(), 1))), no = of(constant(x_.constant(typeOf<bool>(), 0)));
    if (r.join == Join::Semi) return filter(p, found.id());
    if (r.join == Join::Anti) return filter(p, found.choose(no, yes).id());
    throw SqlError("a subquery refers to the query around it in a way that is not supported");
  }

  // ---- Groups ---------------------------------------------------------------------------------------

  /// The last join, if the groups can be in its table: then there is one for each entry, and those who find it add to it.
  const Tree* fusible(const Joins& j, const Tree& t, const Exs& keys) {
    if (!options_.fuse || !t.probe || keys.empty()) return nullptr;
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
      for (const Tree* later = &t; later != k; later = later->probe) last &= !std::ranges::any_of(j.edges, [&](const Edge& e) { return ((e.condition->a->uses | e.condition->b->uses) & set) && ((e.condition->a->uses | e.condition->b->uses) & setOf(*later->build)); });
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
    const Tree* t = chooseOrder(j);
    const Exs& keys = block.keys;
    unsigned __int128 combinations = 1;
    for (const Ex* k : keys) combinations = canBeKey(k) && !(combinations >> 62) && !(widthOf(k, k) >> 62) ? combinations * widthOf(k, k) : static_cast<unsigned __int128>(1) << 63;
    const bool dropped = keys.size() < block.groupBy.size();
    const bool array = options_.arrays && !dropped && combinations <= kMaxGroupsInArray;
    Exs aggregates(arena_);
    const Ex* different = nullptr; // of which equal values count once
    const auto collect = [&](const Ex* e) { forEachAggregate(e, [&](const Ex* a) {
      if (!a->distinct) return;
      if (different && different != a->a) throw SqlError("only one value can be counted without repetitions in a query");
      different = a->a;
    }); };
    for (const Ex* e : block.select) collect(e);
    for (const Ex* e : block.having) collect(e);
    for (const Sort& o : block.orderBy) collect(o.value);

    Pipe* groups = newPipe();
    if (const Tree* last = array || different ? nullptr : fusible(j, *t, keys)) {
      Tree rest = *t;
      if (last == t) rest = *t->probe;
      else rest = *without(*t, last);
      Pipe* p = build(j, rest);
      Pipe* b = build(j, *last->build);
      if (!j.others.empty() || b->multiplies) throw std::logic_error("this join cannot have the groups");
      const auto pairs = takePairs(j, p->relations(), b->relations());
      std::pmr::vector<ExprId> mine(arena_), theirs(arena_);
      for (const KeyPair& k : pairs) mine.push_back(value(*p, k.probe)), theirs.push_back(value(*b, k.build));
      const NodeId table = plan_.add(HashBuild{b->node, plan_.list(theirs), Duplicates::Refuse});
      groups->node = plan_.add(GroupJoin{p->node, table, plan_.list(mine)});
      groups->rows = std::min(b->rows, t->rows), groups->root = UINT32_MAX;
      note("groups: in the entries of the join with {}, about {:.0f}", nameOf(*j.inner[last->build->root]), groups->rows);
      const Source entry{.kind = Source::Kind::Entry, .relations = b->relations(), .node = groups->node, .build = table, .inner = b};
      p->sources.push_back(entry);
      groups->sources.push_back(entry);
      groups->sources.push_back({.kind = Source::Kind::Groups, .relations = p->relations(), .node = groups->node, .inner = p, .pairs = keep(pairs)});
      return groups;
    }

    Pipe* p = build(j, *t);
    if (!j.others.empty()) throw SqlError("a join has no condition that connects it with the others");
    const uint64_t determined = dropped ? q_.determinedBy(block, keys) : 0;
    if (different) {
      Exs inner(keys, arena_);
      if (!std::ranges::contains(inner, different)) inner.push_back(different);
      Pipe* first = newPipe();
      first->rows = groupsOf(inner, p->rows);
      first->node = plan_.add(Aggregate{p->node, valuesOf(*p, inner), Grouping::Hash});
      first->sources.push_back({.kind = Source::Kind::Groups, .relations = p->relations(), .node = first->node, .inner = p, .keys = keep(inner), .determined = determined});
      p = first;
    }
    groups->rows = groupsOf(keys, p->rows);
    groups->node = plan_.add(Aggregate{p->node, valuesOf(*p, keys), array ? Grouping::Array : Grouping::Hash});
    groups->sources.push_back({.kind = Source::Kind::Groups, .relations = p->relations(), .node = groups->node, .inner = p, .keys = keep(keys), .determined = determined, .second = different != nullptr});
    if (!keys.empty()) note("groups: {}, about {:.0f}{}", array ? "in an array" : "in a hash table", groups->rows, dropped ? ", without keys that follow from others" : "");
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

  // ---- Blocks ---------------------------------------------------------------------------------------

  /// The rows of a block. If it is the whole query, they end in a node that can be the result, with a TopK in top_ if they
  /// have an order.
  Pipe* planBlock(Block& block, bool isResult) {
    if (!isResult)
      for (const auto& [known, pipe] : finished_)
        if (known == &block && !pipe->scalar) return newPipe(*pipe);
    Pipe* p;
    if (block.groups) {
      p = planGroups(block);
      if (!block.having.empty()) p->rows *= selectivity(block.having), filter(*p, block.having);
    } else {
      Joins j = prepare(block);
      p = build(j, *chooseOrder(j));
      if (!j.others.empty() || !j.rest.empty()) throw SqlError("a join has no condition that connects it with the others");
    }
    if (block.distinct) {
      Exs keys(arena_);
      for (const Ex* e : block.select)
        if (!std::ranges::contains(keys, e) && (e->uses || e->aggregates)) keys.push_back(e);
      unsigned __int128 combinations = 1;
      for (const Ex* k : keys) combinations = canBeKey(k) && !(combinations >> 62) && !(widthOf(k, k) >> 62) ? combinations * widthOf(k, k) : static_cast<unsigned __int128>(1) << 63;
      if (keys.empty()) keys.push_back(x_.constant(typeOf<Dec<0>>(), 0));
      Pipe* groups = newPipe();
      groups->rows = groupsOf(keys, p->rows);
      groups->node = plan_.add(Aggregate{p->node, valuesOf(*p, keys), options_.arrays && combinations <= kMaxGroupsInArray ? Grouping::Array : Grouping::Hash});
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
  std::vector<double> estimated_; // rows of each relation before its filters
  NodeId top_;
};
} // namespace

void planQuery(Query& query, const PlannerOptions& options, Plan& plan) { Planner(query, options, plan).run(); }

} // namespace umb::sql
