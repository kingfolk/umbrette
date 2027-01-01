#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <format>
#include <map>

#include "sql/bound.h"

namespace umb::sql {

using Kind = Type::Kind;
using Node = ast::Expr::Kind;
using Op = ast::Expr::Op;

namespace {

class Binder {
public:
  Binder(Query& query, std::string_view text, const Catalog& catalog, const BindOptions& options) : q_(query), x_(query.expressions), text_(text), catalog_(catalog), options_(options) {}

  Block* bind(const ast::Select* select) { return bindSelect(select, nullptr, nullptr); }

private:
  using Exs = std::pmr::vector<const Ex*>;

  /// A query after WITH.
  struct Common {
    const ast::With* with;
    const Common* before; // those that it can use itself
    Block* block = nullptr; // if all who use it can share the result
  };
  struct Named {
    std::string_view name;
    const Ex* value;
  };
  /// What a name can mean: a table, or other values that have names.
  struct Visible {
    std::string_view alias;
    Relation* table = nullptr;
    std::span<const std::string_view> names = {}; // of the columns of the table, if they have others
    std::span<const Named> columns = {};
    Relation* through = nullptr; // the relation whose block has the table in it
    std::span<const std::string_view> hidden = {}; // these need the alias
  };
  enum class Phase : uint8_t { From, Where, After }; // After: where there can be aggregates
  struct Scope {
    Block* block;
    Scope* outer;
    Common* common;
    std::pmr::vector<Visible> visible;
    Phase phase = Phase::From;
    bool inAggregate = false;
    bool hasAggregates = false; // also if what is made of them turned out to be the same without them
  };

  [[noreturn]] void fail(const ast::Expr* e, const std::string& what) const { failAt(text_, e->position, what); }
  Block* newBlock() { return new (q_.arena->allocate(sizeof(Block), alignof(Block))) Block(q_.arena); }
  template <class T>
  std::span<T> array(size_t n) { return {static_cast<T*>(q_.arena->allocate(n * sizeof(T), alignof(T))), n}; }
  static std::string describe(const Ex* e) { return e->type.kind == Kind::Enum || e->type.kind == Kind::Text ? "string" : e->type.kind == Kind::Bool ? "condition" : e->type.kind == Kind::Decimal ? "number" : toString(e->type); }
  static bool isNumber(const Ex* e) { return e->type.kind == Kind::Decimal || e->type.kind == Kind::Double; }
  static bool isString(const Ex* e) { return e->type.kind == Kind::Enum || e->type.kind == Kind::Text; }

  // ---- Queries --------------------------------------------------------------------------------------

  Block* bindSelect(const ast::Select* s, Scope* outer, Common* common) {
    Block* block = newBlock();
    for (const ast::With& w : s->with) common = new (q_.arena->allocate(sizeof(Common), alignof(Common))) Common{&w, common};
    Scope scope{block, outer, common, std::pmr::vector<Visible>(q_.arena)};
    for (const ast::TableRef* ref : s->from) bindFrom(ref, scope);
    if (s->from.empty()) failAt(text_, s->position, "a query without FROM is not supported");
    scope.phase = Phase::Where;
    if (s->where) addConditions(s->where, scope, block->where);

    scope.phase = Phase::After;
    const size_t relations = block->relations.size();
    std::pmr::vector<const ast::Expr*> items(q_.arena); // of `select`, null if it was a *
    Exs constants(q_.arena); // the items that mention no column
    for (const ast::Item& item : s->items) {
      if (item.value->kind == Node::Star) {
        expandStar(item.value, scope);
        items.resize(block->select.size());
        continue;
      }
      const uint64_t before = columnsSeen_;
      block->select.push_back(bindAny(item.value, scope));
      if (columnsSeen_ == before) constants.push_back(block->select.back());
      block->names.push_back(!item.alias.empty() ? item.alias : item.value->kind == Node::Column || item.value->kind == Node::Call ? item.value->name : std::string_view("?"));
      items.push_back(item.value);
    }

    // Names in GROUP BY are columns first, and those in ORDER BY are items first.
    const auto itemAt = [&](const ast::Expr* e) -> const Ex* {
      if (e->kind != Node::Number) return nullptr;
      size_t n = 0;
      std::from_chars(e->name.data(), e->name.data() + e->name.size(), n);
      if (n < 1 || n > block->select.size()) fail(e, std::format("there is no item number {}", e->name));
      return block->select[n - 1];
    };
    const auto itemNamed = [&](const ast::Expr* e) -> const Ex* {
      if (e->kind != Node::Column || !e->qualifier.empty()) return nullptr;
      const auto name = std::ranges::find(block->names, e->name);
      return name == block->names.end() ? nullptr : block->select[static_cast<size_t>(name - block->names.begin())];
    };
    if (s->groupByAll) {
      for (const Ex* e : block->select)
        if (!e->aggregates && !std::ranges::contains(constants, e)) addOnce(block->groupBy, e);
    }
    const Ex* constant = nullptr;
    for (const ast::Expr* e : s->groupBy) {
      const Ex* key = itemAt(e);
      if (!key && !(e->kind == Node::Column && e->qualifier.empty() && !find({}, e->name, e, scope, false))) key = bindAny(e, scope);
      if (!key) key = itemNamed(e);
      if (!key) fail(e, std::format("there is no column {}", e->name));
      if (key->aggregates) fail(e, "an aggregate cannot be a key of a group");
      if (key->uses) addOnce(block->groupBy, key); // else it is the same everywhere
      else constant = key;
    }
    if (constant && block->groupBy.empty()) block->groupBy.push_back(constant); // without rows there are no groups
    if (s->having) addConditions(s->having, scope, block->having);
    std::pmr::vector<uint32_t> orders(q_.arena); // the positions of `orderBy` in the text
    for (const ast::Order& o : s->orderBy) {
      const Ex* value = itemAt(o.value);
      if (!value) value = itemNamed(o.value);
      if (!value) value = bindAny(o.value, scope);
      if (s->distinct && std::ranges::find(block->select, value) == block->select.end()) fail(o.value, "the order of different rows can only depend on their values");
      if (value->uses || value->aggregates) block->orderBy.push_back({value, o.descending, o.nullsFirst}), orders.push_back(o.value->position);
    }
    if (s->orderByAll)
      for (const Ex* e : block->select) block->orderBy.push_back({e, false, false}); // `orders` needs no entry, since `select` is checked
    const auto count = [&](const ast::Expr* e) {
      if (e->kind == Node::Parameter && !options_.constants) fail(e, "the number of rows cannot be a parameter");
      const Ex* n = bindExpr(e, scope);
      if (n->kind != Ex::Kind::Constant || n->isNull || n->type != typeOf<Dec<0>>() || n->value < 0) fail(e, "the number of rows has to be a whole number");
      return static_cast<uint64_t>(n->value);
    };
    if (s->limit) block->limit = count(s->limit);
    if (s->offset) block->offset = count(s->offset);

    block->distinct = s->distinct;
    block->groups = s->having || s->groupByAll || !s->groupBy.empty() || scope.hasAggregates;
    if (block->groups && block->relations.size() != relations) failAt(text_, s->position, "a subquery that depends on a group is not supported");
    if (block->groups) {
      const auto require = [&](const Ex* e, uint32_t position) {
        if (!hasOneValue(*block, e)) failAt(text_, position, "this is neither a key of the groups nor an aggregate");
      };
      for (size_t i = 0; i < block->select.size(); ++i) require(block->select[i], i < items.size() && items[i] ? items[i]->position : s->position);
      for (const Ex* e : block->having) require(e, s->having->position);
      for (size_t i = 0; i < orders.size(); ++i) require(block->orderBy[i].value, orders[i]);
    }
    simplify(*block);
    if (block->groups) {
      block->keys = q_.neededKeys(*block);
      for (size_t i = 0; i < block->keys.size(); ++i) groupTexts(*block, block->keys[i]);
    }
    if (block->distinct)
      for (size_t i = 0; i < block->select.size(); ++i) groupTexts(*block, block->select[i]);
    return block;
  }
  /// Whether all rows of a group agree about it because of how it is written.
  static bool hasOneValue(const Block& block, const Ex* e) {
    if (e->kind == Ex::Kind::Aggregate || std::ranges::contains(block.groupBy, e)) return true;
    if (e->kind == Ex::Kind::Column) return !(e->uses & block.ids);
    return (!e->a || hasOneValue(block, e->a)) && (!e->b || hasOneValue(block, e->b)) && (!e->c || hasOneValue(block, e->c));
  }
  /// Texts cannot be keys, but their positions in a dictionary can.
  void groupTexts(Block& block, const Ex* text) {
    if (text->type.kind != Kind::Text) return;
    const Ex* position = q_.ranked(text);
    if (position == text) throw SqlError("these texts cannot be grouped");
    const auto replaced = [&](const Ex* part) -> const Ex* {
      if (part->kind == Ex::Kind::Test && part->a == text) return among(position, [&](std::string_view s) { return TextFilter{.column = 0, .wanted = true, .pattern = part->pattern->pattern, .test = part->pattern->test}.matches(s); });
      return part == text ? position : nullptr;
    };
    for (Exs* all : {&block.keys, &block.groupBy, &block.having, &block.select})
      for (const Ex*& e : *all) e = x_.replace(e, replaced);
    for (Sort& o : block.orderBy) o.value = x_.replace(o.value, replaced);
  }

  static void addOnce(Exs& all, const Ex* e) {
    if (std::ranges::find(all, e) == all.end()) all.push_back(e);
  }

  void expandStar(const ast::Expr* e, Scope& scope) {
    bool found = false;
    const auto add = [&](std::string_view name, const Ex* value) { scope.block->select.push_back(value), scope.block->names.push_back(name); };
    for (const Visible& v : scope.visible) {
      if (!e->qualifier.empty() && v.alias != e->qualifier) continue;
      found = true;
      for (const Named& n : v.columns) add(n.name, n.value);
      if (!v.table) continue;
      const Table& table = *q_.tables[v.table->table].table();
      for (uint32_t i = 0; i < table.columns(); ++i) {
        const std::string_view name = i < v.names.size() ? v.names[i] : table.schema().columns[i].name;
        if (!name.empty() && !(e->qualifier.empty() && std::ranges::contains(v.hidden, name))) add(name, columnOf(v, i));
      }
    }
    if (!found) fail(e, std::format("there is no table {}", e->qualifier));
  }

  // ---- FROM -----------------------------------------------------------------------------------------

  void bindFrom(const ast::TableRef* ref, Scope& scope) {
    using RefKind = ast::TableRef::Kind;
    switch (ref->kind) {
    case RefKind::Table: {
      for (Common* c = scope.common; c; c = const_cast<Common*>(c->before)) {
        if (c->with->name != ref->name) continue;
        if (!c->block) {
          Block* block = bindSelect(c->with->query, nullptr, const_cast<Common*>(c->before));
          if (block->isPlain()) return addBlock(block, ref->alias, ref->columns.empty() ? c->with->columns : ref->columns, ref->position, scope); // each use has its own
          c->block = block;
        }
        return addBlock(c->block, ref->alias, ref->columns.empty() ? c->with->columns : ref->columns, ref->position, scope);
      }
      Relation* r = q_.addRelation(scope.block);
      r->name = ref->alias;
      r->table = tableNamed(ref);
      addVisible({.alias = ref->alias, .table = r, .names = ref->columns}, ref->position, scope);
      return;
    }
    case RefKind::Query: return addBlock(bindSelect(ref->query, nullptr, scope.common), ref->alias, ref->columns, ref->position, scope);
    case RefKind::Cross:
    case RefKind::Inner: {
      bindFrom(ref->left, scope);
      const size_t right = scope.visible.size();
      bindFrom(ref->right, scope);
      if (ref->on) addConditions(ref->on, scope, scope.block->where);
      joinUsing(ref, scope, right, scope.block->where);
      return;
    }
    case RefKind::Left: {
      bindFrom(ref->left, scope);
      const size_t right = scope.visible.size();
      Relation* r;
      if (ref->right->kind == RefKind::Table && !isCommon(ref->right->name, scope)) {
        r = q_.addRelation(scope.block);
        r->name = ref->right->alias, r->table = tableNamed(ref->right), r->join = Join::Outer;
        addVisible({.alias = ref->right->alias, .table = r, .names = ref->right->columns}, ref->right->position, scope);
      } else { // the block on its own, of which all columns can be missing
        Block* block = newBlock();
        Scope inner{block, nullptr, scope.common, std::pmr::vector<Visible>(q_.arena)};
        bindFrom(ref->right, inner);
        simplify(*block);
        r = q_.addRelation(scope.block);
        r->name = ref->right->alias, r->block = block, r->join = Join::Outer;
        for (Visible v : inner.visible) {
          v.through = r;
          addVisible(v, ref->right->position, scope);
        }
      }
      if (ref->on) addConditions(ref->on, scope, r->on);
      joinUsing(ref, scope, right, r->on);
      return;
    }
    }
  }
  bool isCommon(std::string_view name, const Scope& scope) const {
    for (const Common* c = scope.common; c; c = c->before)
      if (c->with->name == name) return true;
    return false;
  }

  uint32_t tableNamed(const ast::TableRef* ref) {
    auto table = catalog_.find(ref->name);
    if (!table) failAt(text_, ref->position, std::format("there is no table {}", ref->name));
    for (uint32_t i = 0; i < q_.tables.size(); ++i)
      if (q_.tables[i].table() == table) return i;
    if (ref->columns.size() > table->columns()) failAt(text_, ref->position, std::format("table {} has fewer columns", ref->name));
    q_.tables.emplace_back(std::move(table));
    return static_cast<uint32_t>(q_.tables.size() - 1);
  }

  void addVisible(const Visible& v, uint32_t position, Scope& scope) {
    for (const Visible& other : scope.visible)
      if (!v.alias.empty() && other.alias == v.alias) failAt(text_, position, std::format("there are two tables with the name {}", v.alias));
    scope.visible.push_back(v);
  }

  /// The rows of a block under a name. If it only joins and filters, it becomes a part of the block around it.
  void addBlock(Block* block, std::string_view alias, std::span<const std::string_view> names, uint32_t position, Scope& scope) {
    if (names.size() > block->select.size()) failAt(text_, position, std::format("{} has fewer columns", alias));
    const auto columns = array<Named>(block->select.size());
    const auto nameOf = [&](size_t i) { return i < names.size() ? names[i] : block->names[i]; };
    if (block->isPlain()) {
      for (size_t i = 0; i < columns.size(); ++i) columns[i] = {nameOf(i), block->select[i]};
      for (Relation* r : block->relations) scope.block->relations.push_back(r);
      scope.block->ids |= block->ids;
      for (const Ex* e : block->where) scope.block->where.push_back(e);
    } else {
      Relation* r = q_.addRelation(scope.block);
      r->name = alias, r->block = block;
      for (size_t i = 0; i < columns.size(); ++i) columns[i] = {nameOf(i), columnOf(r, static_cast<uint32_t>(i))};
    }
    addVisible({.alias = alias, .columns = columns}, position, scope);
  }

  void joinUsing(const ast::TableRef* ref, Scope& scope, size_t right, Exs& to) {
    if (ref->usingColumns.empty()) return;
    const auto at = ast::Expr{.kind = Node::Column, .position = ref->position};
    for (std::string_view name : ref->usingColumns) {
      const Ex *a = nullptr, *b = nullptr;
      for (size_t i = 0; i < scope.visible.size(); ++i) {
        if (std::ranges::contains(scope.visible[i].hidden, name)) continue;
        if (const Ex* e = findIn(scope.visible[i], name)) (i < right ? a : b) = e;
      }
      if (!a || !b) fail(&at, std::format("not both sides have a column {}", name));
      to.push_back(compare(BinaryOp::Equal, a, b, &at));
    }
    for (size_t i = right; i < scope.visible.size(); ++i) scope.visible[i].hidden = ref->usingColumns;
  }

  // ---- Names ----------------------------------------------------------------------------------------

  /// A column of the result of a block.
  const Ex* columnOf(const Relation* r, uint32_t i) {
    const Ex* inner = r->block->select[i];
    return x_.column(r->id, i, inner->type, inner->nullable || r->join == Join::Outer, inner->lo, inner->hi);
  }
  const Ex* columnOf(const Visible& v, uint32_t i) {
    const ColumnSchema& s = q_.tables[v.table->table].need(i);
    const __int128 lo = __int128{s.base} + std::max<uint64_t>(s.min, s.nullable), hi = __int128{s.base} + s.max;
    const bool known = s.type.kind != Kind::Double && s.type.kind != Kind::Text;
    const Ex* e = x_.column(v.table->id, i, s.type, s.nullable || v.table->join == Join::Outer, known ? static_cast<int64_t>(lo) : INT64_MIN, known ? static_cast<int64_t>(std::max(lo, hi)) : INT64_MAX);
    return through(v, e);
  }
  const Ex* through(const Visible& v, const Ex* e) { return v.through ? exported(v.through, e) : e; }
  /// A value of the block behind a relation, as a column of that.
  const Ex* exported(const Relation* r, const Ex* e) {
    auto& select = r->block->select;
    const auto it = std::ranges::find(select, e);
    const auto i = static_cast<uint32_t>(it - select.begin());
    if (it == select.end()) select.push_back(e), r->block->names.push_back("");
    return columnOf(r, i);
  }

  const Ex* findIn(const Visible& v, std::string_view name) {
    for (const Named& n : v.columns)
      if (n.name == name) return through(v, n.value);
    if (!v.table) return nullptr;
    if (!v.names.empty()) {
      const auto it = std::ranges::find(v.names, name);
      if (it != v.names.end()) return columnOf(v, static_cast<uint32_t>(it - v.names.begin()));
    }
    const auto i = q_.tables[v.table->table].table()->find(name);
    return i && *i >= v.names.size() ? columnOf(v, *i) : nullptr;
  }
  /// Null if there is no such column.
  const Ex* find(std::string_view qualifier, std::string_view name, const ast::Expr* at, Scope& scope, bool outside) {
    for (Scope* s = &scope; s; s = s->outer) {
      const Ex* found = nullptr;
      bool table = false;
      for (const Visible& v : s->visible) {
        if (qualifier.empty() ? std::ranges::contains(v.hidden, name) : v.alias != qualifier) continue;
        table = true;
        const Ex* e = findIn(v, name);
        if (e && found && e != found) fail(at, std::format("there are several columns with the name {}", name));
        if (e) found = e;
      }
      if (found) return found;
      if (!outside || (table && !qualifier.empty())) break;
    }
    return nullptr;
  }

  // ---- Conditions -----------------------------------------------------------------------------------

  /// Adds what has to hold. Subqueries become joins of the block.
  void addConditions(const ast::Expr* e, Scope& scope, Exs& to) {
    if (e->kind == Node::Binary && e->op == Op::And) return addConditions(e->a, scope, to), addConditions(e->b, scope, to);
    const bool negated = e->kind == Node::Not;
    const ast::Expr* inner = negated ? e->a : e;
    if (&to == &scope.block->where && (inner->kind == Node::Exists || (inner->kind == Node::In && inner->query))) {
      const Join join = negated != inner->negated ? Join::Anti : Join::Semi;
      if (const Ex* condition = addSubquery(inner, scope, join)) to.push_back(join == Join::Anti ? x_.unary(UnaryOp::Not, condition) : condition);
      return;
    }
    const Ex* condition = bindCondition(e, scope, true);
    forEachPart(BinaryOp::And, condition, [&](const Ex* part) {
      if (part->kind != Ex::Kind::Constant || part->isNull || !part->value) addOnce(to, part);
    });
  }
  /// `nullIsFalse` if it makes no difference which of them it is.
  const Ex* bindCondition(const ast::Expr* e, Scope& scope, bool nullIsFalse = false) {
    nullIsFalse_ = nullIsFalse;
    const Ex* condition = bindExpr(e, scope);
    if (condition->isNull) return x_.null(typeOf<bool>());
    if (condition->type.kind != Kind::Bool) fail(e, std::format("a {} is not a condition", describe(condition)));
    return condition;
  }

  /// Takes the conditions out of the block that refer to what is around it.
  Exs takeOuter(Block& block) {
    Exs outer(q_.arena);
    std::erase_if(block.where, [&](const Ex* e) { return e->uses & ~block.ids && (outer.push_back(e), true); });
    return outer;
  }
  /// The expression as the block around it sees it, where only `r` has the values of the block.
  const Ex* lifted(const Ex* e, const Relation* r) {
    return x_.replace(e, [&](const Ex* part) { return part->uses && !(part->uses & ~r->block->ids) ? exported(r, part) : nullptr; });
  }

  /// Whether a value is in the result of a query, where nulls matter: if it is not there, but is null or the result has
  /// one, nobody knows, unless there is no result at all.
  const Ex* isIn(const ast::Expr* e, Scope& scope, const Ex* found, const Ex* value, bool resultHasNulls) {
    const auto none = [&](bool nulls) { // whether there are no rows, or none with a null
      Block* block = bindSelect(e->query, &scope, scope.common);
      if (!block->isPlain()) {
        Block* outer = newBlock();
        Relation* r = q_.addRelation(outer);
        r->block = block;
        outer->select.push_back(columnOf(r, 0)), outer->names.push_back("");
        block = outer;
      }
      if (nulls) block->where.push_back(x_.unary(UnaryOp::IsNull, block->select[0]));
      block->select[0] = x_.aggregate(Function::CountRows, nullptr, false);
      block->groups = true, block->orderBy.clear();
      return x_.binary(BinaryOp::Equal, x_.scalar(block), x_.constant(typeOf<Dec<0>>(), 0));
    };
    const Ex *yes = x_.constant(typeOf<bool>(), 1), *no = x_.constant(typeOf<bool>(), 0);
    const Ex* known = resultHasNulls ? none(true) : yes;
    if (value->nullable) known = x_.both(known, x_.unary(UnaryOp::Not, x_.unary(UnaryOp::IsNull, value)));
    return x_.choose(found, yes, x_.choose(none(false), no, x_.choose(known, no, x_.null(typeOf<bool>()))));
  }

  /// exists (...) or a in (...) as a relation. Returns the condition if that is not a join.
  const Ex* addSubquery(const ast::Expr* e, Scope& scope, Join join, bool nullIsFalse = false) {
    if (scope.phase != Phase::Where) fail(e, "such a subquery is only supported in WHERE");
    const Ex* value = e->kind == Node::In ? bindExpr(e->a, scope) : nullptr;
    Block* block = bindSelect(e->query, &scope, scope.common);
    if (block->limit == UINT64_MAX && !block->offset) block->distinct = false, block->orderBy.clear(); // makes no difference here
    const bool plain = block->isPlain();
    Exs on = takeOuter(*block);
    if (!plain && !on.empty()) fail(e, "a subquery with groups or a limit cannot refer to the query around it here");
    const Ex* link = nullptr;
    bool nullsMatter = false, resultHasNulls = false;
    if (value) {
      if (block->select.size() != 1) fail(e, "the subquery has to have one column");
      if (join != Join::Semi && !(nullIsFalse && join == Join::Mark) && (value->nullable || block->select[0]->nullable)) {
        if (!on.empty()) fail(e, "a subquery that refers to the query around it is only supported here for values that cannot be null");
        nullsMatter = true, resultHasNulls = block->select[0]->nullable;
        join = Join::Mark;
      }
      link = compare(BinaryOp::Equal, block->select[0], value, e);
      if (plain) on.push_back(link);
    } else if (on.empty()) { // nothing to join: whether there are any rows at all
      if (!plain) fail(e, "EXISTS with groups or a limit is not supported");
      block->select.assign(1, x_.aggregate(Function::CountRows, nullptr, false));
      block->names.assign(1, "");
      block->groups = true;
      const Ex* some = x_.binary(BinaryOp::Less, x_.constant(typeOf<Dec<0>>(), 0), x_.scalar(block));
      return some;
    }

    Relation* r;
    if (plain && block->relations.size() == 1 && block->relations[0]->join == Join::Inner) {
      r = block->relations[0];
      scope.block->relations.push_back(r);
      scope.block->ids |= r->bit();
      r->on.assign(block->where.begin(), block->where.end());
      r->on.insert(r->on.end(), on.begin(), on.end());
    } else {
      r = q_.addRelation(scope.block);
      r->block = block;
      if (plain) {
        block->select.clear(), block->names.clear();
        for (const Ex* c : on) r->on.push_back(lifted(c, r));
      } else {
        r->on.push_back(x_.replace(link, [&](const Ex* part) { return part == block->select[0] ? columnOf(r, 0) : nullptr; }));
      }
    }
    r->join = join;
    if (nullsMatter) return isIn(e, scope, x_.column(r->id, Ex::kFound, typeOf<bool>(), false, 0, 1), value, resultHasNulls);
    return nullptr;
  }
  /// The same where the condition is only a part of an expression.
  const Ex* bindMark(const ast::Expr* e, Scope& scope, bool nullIsFalse) {
    if (const Ex* condition = addSubquery(e, scope, Join::Mark, nullIsFalse && !e->negated)) return e->negated ? x_.unary(UnaryOp::Not, condition) : condition;
    const Relation* r = scope.block->relations.back();
    const Ex* found = x_.column(r->id, Ex::kFound, typeOf<bool>(), false, 0, 1);
    return e->negated ? x_.unary(UnaryOp::Not, found) : found;
  }

  /// A subquery with one value.
  const Ex* bindScalar(const ast::Expr* e, Scope& scope) {
    Block* block = bindSelect(e->query, &scope, scope.common);
    if (block->select.size() != 1) fail(e, "the subquery has to have one column");
    if (block->select[0]->type.kind == Kind::Text) block->select[0] = q_.ranked(block->select[0]);
    const Exs outer = takeOuter(*block);
    const Ex* value = block->select[0];
    if (value->uses & ~block->ids) fail(e, "the value of this subquery depends on the query around it, which is not supported");
    if (outer.empty()) {
      return x_.scalar(block);
    }

    // One row for each combination of what the conditions compare, and a join with that.
    if (scope.phase != Phase::Where) fail(e, "such a subquery is only supported in WHERE");
    const bool groups = block->groups;
    if ((groups && !block->groupBy.empty()) || block->distinct || block->limit != UINT64_MAX || block->offset || !block->having.empty()) fail(e, "this subquery refers to the query around it in a way that is not supported");
    Relation* r = q_.addRelation(scope.block);
    r->block = block, r->join = Join::Outer, r->single = !groups; // a group is the only one with its keys
    block->orderBy.clear();
    for (const Ex* c : outer) {
      const Ex *in = c->a, *out = c->b;
      if (c->kind == Ex::Kind::Binary && c->binary == BinaryOp::Equal && in->uses & ~block->ids) std::swap(in, out);
      if (c->kind != Ex::Kind::Binary || c->binary != BinaryOp::Equal || in->uses & ~block->ids || !in->uses || out->uses & block->ids) fail(e, "this subquery refers to the query around it with more than an equality, which is not supported");
      if (groups) addOnce(block->groupBy, in);
      r->on.push_back(x_.binary(BinaryOp::Equal, exported(r, in), out));
    }
    if (groups) block->keys = q_.neededKeys(*block);
    const Ex* found = columnOf(r, 0);
    if (!groups) return found;
    // Without rows there is no group, but the subquery still has a row: its counts are 0 and its other aggregates are null. So
    // the value can be anything, and the column that the join leaves null says the same only if this is null for sure.
    const Ex* missing = x_.replace(value, [&](const Ex* part) -> const Ex* {
      if (part->kind != Ex::Kind::Aggregate) return nullptr;
      return part->function == Function::Count || part->function == Function::CountRows ? x_.constant(part->type, 0) : x_.null(part->type);
    });
    if (isNullWith(missing, 0)) return found;
    return x_.choose(x_.unary(UnaryOp::IsNull, r->on[0]->a), missing, found);
  }

  // ---- Expressions ----------------------------------------------------------------------------------

  /// Also a string on its own.
  const Ex* bindAny(const ast::Expr* e, Scope& scope) {
    if (e->kind != Node::String) return bindExpr(e, scope);
    return inNames(e->name, {.kind = Kind::Enum, .names = namesOf({std::string(e->name)})}, e);
  }

  const Ex* bindExpr(const ast::Expr* e, Scope& scope) {
    const bool nullIsFalse = std::exchange(nullIsFalse_, false); // only for this one and not for its operands
    switch (e->kind) {
    case Node::Column: {
      ++columnsSeen_;
      const Ex* found = find(e->qualifier, e->name, e, scope, true);
      if (!found) fail(e, e->qualifier.empty() ? std::format("there is no column {}", e->name) : std::format("there is no column {}.{}", e->qualifier, e->name));
      return found;
    }
    case Node::Star: fail(e, "a * cannot be used here");
    case Node::Number: return number(e);
    case Node::String: fail(e, "this string is not compared with anything");
    case Node::Date: return x_.constant(typeOf<Date>(), day(e->name, e));
    case Node::Interval: fail(e, "an interval can only be added to a date");
    case Node::Bool: return x_.constant(typeOf<bool>(), e->amount);
    case Node::Null: return x_.null(typeOf<Dec<0>>());
    case Node::Parameter: fail(e, "the type of this parameter is not known, which needs a cast such as cast(? as decimal(12, 2))");
    case Node::Not: return x_.unary(UnaryOp::Not, bindCondition(e->a, scope));
    case Node::Minus: {
      const Ex* a = bindExpr(e->a, scope);
      if (!isNumber(a)) fail(e, std::format("there is no negative {}", describe(a)));
      return x_.binary(BinaryOp::Sub, x_.constant(a->type, 0), a);
    }
    case Node::Binary:
      if (e->op == Op::And || e->op == Op::Or) {
        const Ex* a = bindCondition(e->a, scope, nullIsFalse);
        const Ex* b = bindCondition(e->b, scope, nullIsFalse);
        return e->op == Op::And ? x_.both(a, b) : factored(x_.either(a, b));
      }
      return bindBinary(e, scope);
    case Node::Between: {
      const Ex* both = x_.both(compare(BinaryOp::LessEqual, e->b, e->a, e, scope), compare(BinaryOp::LessEqual, e->a, e->c, e, scope));
      return e->negated ? x_.unary(UnaryOp::Not, both) : both;
    }
    case Node::In: {
      if (e->query) return bindMark(e, scope, nullIsFalse);
      const Ex* any = bindIn(e, scope);
      return e->negated ? x_.unary(UnaryOp::Not, any) : any;
    }
    case Node::Exists: return bindMark(e, scope, true);
    case Node::Like: {
      const Ex* a = bindAny(e->a, scope);
      if (e->b->kind != Node::String) fail(e->b, e->b->kind == Node::Parameter ? "a pattern cannot be a parameter" : "the pattern has to be a string");
      if (!isString(a)) fail(e, std::format("a {} is not like a string", describe(a)));
      const LikePattern pattern(e->b->name);
      const Ex* like = a->type.kind == Kind::Text ? x_.test(a, TextFilter::Test::Like, pattern) : among(a, [&](std::string_view s) { return pattern.matches(s); });
      return e->negated ? x_.unary(UnaryOp::Not, like) : like;
    }
    case Node::IsNull: {
      const Ex* isNull = e->a->kind == Node::Parameter ? parameter(Slot{.parameter = numberOf(e->a), .use = Slot::Use::IsNull, .type = typeOf<bool>()}, e) : x_.unary(UnaryOp::IsNull, bindExpr(e->a, scope));
      return e->negated ? x_.unary(UnaryOp::Not, isNull) : isNull;
    }
    case Node::Case: return bindCase(e, scope);
    case Node::Call: return bindCall(e, scope);
    case Node::Cast: return bindCast(e, scope);
    case Node::Extract: return partOfDate(e->name, bindExpr(e->a, scope), e);
    case Node::Scalar: return bindScalar(e, scope);
    }
    std::unreachable();
  }

  const Ex* number(const ast::Expr* e) {
    int64_t value = 0;
    unsigned scale = 0;
    bool point = false;
    for (char c : e->name) {
      if (c == '.') {
        if (point) fail(e, std::format("{} is not a number", e->name));
        point = true;
        continue;
      }
      scale += point;
      if (__builtin_mul_overflow(value, 10, &value) || __builtin_add_overflow(value, c - '0', &value) || scale > 18) fail(e, std::format("the number {} has too many digits", e->name));
    }
    return x_.constant({.kind = Kind::Decimal, .scale = static_cast<uint8_t>(scale)}, value);
  }

  // Dates are days since 1992-01-01.
  static constexpr std::chrono::sys_days kFirstDay = std::chrono::year{1992} / 1 / 1;
  int64_t day(std::string_view s, const ast::Expr* at) const {
    const auto known = parseDay(s);
    if (!known) fail(at, std::format("'{}' is not a date such as 1995-03-15", s));
    return *known;
  }

  // ---- Parameters -----------------------------------------------------------------------------------

  uint32_t numberOf(const ast::Expr* e) {
    const auto n = static_cast<uint32_t>(e->amount);
    q_.parameters = std::max(q_.parameters, n + 1);
    return n;
  }
  const Ex* parameter(const Slot& slot, const ast::Expr* at) {
    if (options_.constants && slot.parameter < kLiterals) {
      try {
        const auto [value, null] = valueFor(slot, *options_.constants);
        return null ? x_.null(slot.type) : x_.constant(slot.use == Slot::Use::Fits ? typeOf<bool>() : slot.type, value);
      } catch (const SqlError& e) {
        fail(at, e.what());
      }
    }
    const auto known = std::ranges::find(q_.slots, slot);
    const auto position = static_cast<uint32_t>(known - q_.slots.begin());
    if (known == q_.slots.end()) q_.slots.push_back(slot);
    return x_.parameter(position, slot);
  }
  /// With a type that is in the query. `digits` are those of a decimal.
  const Ex* typedParameter(const ast::Expr* e, const Type& type, int64_t digits, const ast::Expr* at) {
    Slot slot{.parameter = numberOf(e), .type = type};
    if (type.kind == Kind::Text) fail(at, "a parameter can only be a string where it is compared with a column");
    if (type.kind == Kind::Date) slot.lo = *parseDay("0001-01-01"), slot.hi = *parseDay("9999-12-31");
    if (type.kind == Kind::Decimal) {
      slot.hi = INT64_MAX;
      if (digits < 19)
        for (slot.hi = 1; digits > 0; --digits) slot.hi *= 10;
      slot.hi -= digits < 19, slot.lo = -slot.hi;
    }
    return parameter(slot, at);
  }
  /// Just outside of what `e` can be.
  static int64_t below(const Ex* e) { return e->lo > -INT64_MAX ? e->lo - 1 : -INT64_MAX; }
  static int64_t above(const Ex* e) { return e->hi < INT64_MAX ? e->hi + 1 : INT64_MAX; }

  /// With a parameter, which is the left side if `swapped`. It gets the type of `a`.
  const Ex* compareWithParameter(BinaryOp op, const Ex* a, uint32_t number, bool swapped, const ast::Expr* at) {
    if (a->isNull) return x_.null(typeOf<bool>());
    a = q_.ranked(a);
    Slot slot{.parameter = number, .type = a->type};
    if (a->type.kind != Kind::Double && a->type.kind != Kind::Bool) {
      slot.use = op == BinaryOp::Equal || op == BinaryOp::NotEqual ? Slot::Use::Equal : (op == BinaryOp::Less) != swapped ? Slot::Use::Above : Slot::Use::Below;
      slot.lo = below(a), slot.hi = above(a), slot.clamps = true;
    }
    const Ex* p = parameter(slot, at);
    if (p->isNull) return x_.null(typeOf<bool>());
    const Ex* holds = swapped ? relate(op, p, a) : relate(op, a, p);
    if (slot.use != Slot::Use::Equal || slot.lo > -INT64_MAX || slot.hi < INT64_MAX) return holds;
    slot.use = Slot::Use::Fits;
    const Ex* fits = parameter(slot, at);
    const Ex* otherwise = x_.constant(typeOf<bool>(), op == BinaryOp::NotEqual);
    if (a->nullable) return x_.choose(fits, holds, x_.choose(x_.unary(UnaryOp::IsNull, a), x_.null(typeOf<bool>()), otherwise));
    return op == BinaryOp::Equal ? x_.both(fits, holds) : x_.either(x_.unary(UnaryOp::Not, fits), holds);
  }
  /// A parameter with a type of its own, for a comparison with `other`. The fewer values it can have, the simpler is the code.
  const Ex* narrowed(const Ex* p, const Ex* other) {
    if (p->kind != Ex::Kind::Parameter || (p->type.kind != Kind::Decimal && p->type.kind != Kind::Date)) return p;
    Slot slot = q_.slots[p->column];
    slot.lo = std::max(slot.lo, below(other)), slot.hi = std::min(slot.hi, above(other)), slot.clamps = true;
    return slot.lo <= slot.hi ? parameter(slot, nullptr) : p;
  }
  /// Whether this literal should be a parameter.
  bool varies(const Ex* literal, const Ex* other) const { return options_.literals && literal->kind == Ex::Kind::Constant && other->kind != Ex::Kind::Constant && other->type.kind != Kind::Text; }
  uint32_t literal(Argument a) {
    std::vector<Argument>& all = *options_.literals;
    const auto known = std::ranges::find(all, a); // as in GROUP BY a < 5, where the same expression is in SELECT
    const auto number = static_cast<uint32_t>(known - all.begin());
    if (known == all.end()) all.push_back(std::move(a));
    return kLiterals + number;
  }
  uint32_t literal(const Ex* e) {
    switch (e->type.kind) {
    case Kind::Date: return literal(dayToString(e->value));
    case Kind::Bool: return literal(Argument(e->value != 0));
    case Kind::Double: return literal(Argument(std::bit_cast<double>(e->value)));
    default: return literal(Argument::decimal(e->value, e->type.scale));
    }
  }

  // ---- Arithmetic and comparisons -------------------------------------------------------------------

  const Ex* bindBinary(const ast::Expr* e, Scope& scope) {
    switch (e->op) {
    case Op::Less: return compare(BinaryOp::Less, e->a, e->b, e, scope);
    case Op::LessEqual: return compare(BinaryOp::LessEqual, e->a, e->b, e, scope);
    case Op::Greater: return compare(BinaryOp::Less, e->b, e->a, e, scope);
    case Op::GreaterEqual: return compare(BinaryOp::LessEqual, e->b, e->a, e, scope);
    case Op::Equal: return compare(BinaryOp::Equal, e->a, e->b, e, scope);
    case Op::NotEqual: return compare(BinaryOp::NotEqual, e->a, e->b, e, scope);
    default: break;
    }
    if (e->b->kind == Node::Interval) return addInterval(e, scope);
    const Ex *a = bindExpr(e->a, scope), *b = bindExpr(e->b, scope);
    if (a->type.kind == Kind::Date && b->type.kind == Kind::Date && e->op == Op::Sub) return x_.binary(BinaryOp::Sub, x_.unary(UnaryOp::Days, a), x_.unary(UnaryOp::Days, b));
    if (a->type.kind == Kind::Date && b->type == typeOf<Dec<0>>() && b->kind == Ex::Kind::Constant && !b->isNull && std::abs(b->value) <= 100'000 && (e->op == Op::Add || e->op == Op::Sub))
      return shifted(a, 0, static_cast<int32_t>(e->op == Op::Add ? b->value : -b->value), e);
    if (!isNumber(a) || !isNumber(b)) fail(e, std::format("there is no arithmetic for a {} and a {}", describe(a), describe(b)));
    if (e->op == Op::Div) return x_.binary(BinaryOp::Div, x_.toDouble(a), x_.toDouble(b)); // also of whole numbers, as in DuckDB
    if (a->type.kind == Kind::Double || b->type.kind == Kind::Double) {
      a = x_.toDouble(a), b = x_.toDouble(b);
    } else if (e->op == Op::Mul) {
      if (a->type.scale + b->type.scale > 18) fail(e, "the product has more than 18 digits behind the point");
    } else {
      const unsigned scale = std::max(a->type.scale, b->type.scale);
      a = x_.rescale(a, scale), b = x_.rescale(b, scale);
    }
    return x_.binary(e->op == Op::Add ? BinaryOp::Add : e->op == Op::Sub ? BinaryOp::Sub : BinaryOp::Mul, a, b);
  }
  const Ex* addInterval(const ast::Expr* e, Scope& scope) {
    const Ex* a = e->a->kind == Node::Parameter ? typedParameter(e->a, typeOf<Date>(), 0, e->a) : bindExpr(e->a, scope);
    const bool varies = a->kind == Ex::Kind::Parameter;
    if (a->type.kind != Kind::Date || (e->op != Op::Add && e->op != Op::Sub)) fail(e, "an interval can only be added to a date");
    if (a->isNull) return a;
    const int64_t n = e->op == Op::Add ? e->b->amount : -e->b->amount;
    if (n > 100'000 || n < -100'000) fail(e, "the interval is too long");
    const std::string_view unit = e->b->name;
    const auto months = static_cast<int32_t>(unit == "year" ? 12 * n : unit == "month" ? n : 0), days = static_cast<int32_t>(unit == "week" ? 7 * n : unit == "day" ? n : 0);
    if (a->kind == Ex::Kind::Constant) return x_.constant(a->type, addToDay(a->value, months, days));
    if (!varies) return shifted(a, months, days, e);
    Slot slot = q_.slots[a->column];
    if (months && (slot.months || slot.days)) fail(e, "months can only be added to a parameter before anything else");
    slot.months += months, slot.days += days;
    return parameter(slot, e);
  }

  const Ex* compare(BinaryOp op, const ast::Expr* a, const ast::Expr* b, const ast::Expr* at, Scope& scope) {
    const auto hasNoType = [](const ast::Expr* e) { return e->kind == Node::String || e->kind == Node::Parameter; }; // on its own
    if (hasNoType(b) && !hasNoType(a)) return compareTo(op, bindExpr(a, scope), b, at, scope);
    if (hasNoType(a) && !hasNoType(b)) return compareTo(op, bindExpr(b, scope), a, at, scope, true);
    return compare(op, bindAny(a, scope), bindAny(b, scope), at);
  }
  /// With `b`, which is the left side if `swapped`.
  const Ex* compareTo(BinaryOp op, const Ex* a, const ast::Expr* b, const ast::Expr* at, Scope& scope, bool swapped = false) {
    if (b->kind == Node::Parameter) return compareWithParameter(op, a, numberOf(b), swapped, b);
    if (b->kind == Node::String) return compareWith(op, a, b->name, swapped, b);
    const Ex* other = bindExpr(b, scope);
    return swapped ? compare(op, other, a, at) : compare(op, a, other, at);
  }
  const Ex* compare(BinaryOp op, const Ex* a, const Ex* b, const ast::Expr* at) {
    if (a->isNull || b->isNull) return x_.null(typeOf<bool>());
    if (isNumber(a) == isNumber(b) && !isString(a) && !isString(b)) {
      if (varies(b, a) && (isNumber(a) || a->type == b->type)) return compareWithParameter(op, a, literal(b), false, at);
      if (varies(a, b) && (isNumber(a) || a->type == b->type)) return compareWithParameter(op, b, literal(a), true, at);
    }
    if (isNumber(a) && isNumber(b)) {
      if (a->type.kind == Kind::Double || b->type.kind == Kind::Double) return x_.binary(op, x_.toDouble(a), x_.toDouble(b));
      a = shortened(a, b->type.scale), b = shortened(b, a->type.scale);
      const unsigned scale = std::max(a->type.scale, b->type.scale);
      a = x_.rescale(a, scale), b = x_.rescale(b, scale);
      return x_.binary(op, narrowed(a, b), narrowed(b, a));
    }
    if (isString(a) && isString(b)) {
      a = q_.ranked(a), b = q_.ranked(b);
      if (a->type != b->type) return compareStrings(op, a, b);
    }
    if (a->type != b->type) fail(at, std::format("a {} cannot be compared with a {}", describe(a), describe(b)));
    return relate(op, narrowed(a, b), narrowed(b, a));
  }
  /// A comparison of positions in different dictionaries.
  const Ex* compareStrings(BinaryOp op, const Ex* a, const Ex* b) {
    using Change = StringChange::Kind;
    const auto placed = [&](const Ex* x, const Ex* in, StringChange::Kind kind) { return translated(x, q_.changed(*x->type.names, {kind, in->type.names}).by, in->type); };
    if (op == BinaryOp::Less) return relate(BinaryOp::LessEqual, placed(a, b, Change::After), b);
    if (op == BinaryOp::LessEqual) return relate(BinaryOp::LessEqual, placed(a, b, Change::Before), b);
    // A column without equal values stays as it is, because the planner knows that. Else the larger dictionary goes.
    if (isUnique(a) || (!isUnique(b) && a->type.names->size < b->type.names->size)) return relate(op, a, placed(b, a, Change::Same));
    return relate(op, placed(a, b, Change::Same), b);
  }
  bool isUnique(const Ex* e) const {
    if (e->kind != Ex::Kind::Column || e->column == Ex::kFound) return false;
    const Relation& r = *q_.relations[e->relation];
    return !r.block && q_.tables[r.table].table()->schema().columns[e->column].unique;
  }
  const Ex* translated(const Ex* a, const plan::Translation* by, Type type) {
    const auto numbers = by->numbers.subspan(1);
    if (by->base || by->largest > UINT8_MAX || numbers.size() > 1 << 16) return x_.translated(a, by, type);
    const auto bytes = array<uint8_t>(numbers.size());
    std::ranges::transform(numbers, bytes.begin(), [](uint32_t n) { return static_cast<uint8_t>(n); });
    return x_.map(a, by->first, bytes, type);
  }
  /// A comparison of two values of the same type. Plans only have some of them for conditions.
  const Ex* relate(BinaryOp op, const Ex* a, const Ex* b) {
    if (a->type.kind != Kind::Bool || (op != BinaryOp::Equal && op != BinaryOp::NotEqual)) return x_.binary(op, a, b);
    const auto negated = [&](const Ex* e) { return x_.unary(UnaryOp::Not, e); };
    const Ex* same = x_.either(x_.both(a, b), x_.both(negated(a), negated(b)));
    return op == BinaryOp::Equal ? same : negated(same);
  }
  /// The same number with fewer zeros behind the point, if it has more digits there than `scale`: 0.0600 is 0.06. That
  /// makes no difference for a comparison, except that larger numbers fit.
  const Ex* shortened(const Ex* e, unsigned scale) {
    if (e->type.kind != Kind::Decimal || e->type.scale <= scale) return e;
    if (e->kind == Ex::Kind::Constant) {
      int64_t value = e->value;
      unsigned s = e->type.scale;
      while (s > scale && value % 10 == 0) value /= 10, --s;
      return s == e->type.scale ? e : x_.constant({.kind = Kind::Decimal, .scale = static_cast<uint8_t>(s)}, value);
    }
    if (e->kind == Ex::Kind::Binary && e->binary == BinaryOp::Mul) {
      const auto operand = [&](const Ex* k, const Ex* other) { return k->kind == Ex::Kind::Constant ? shortened(k, other->type.scale >= scale ? 0 : scale - other->type.scale) : k; };
      const Ex* a = operand(e->a, e->b);
      return x_.binary(BinaryOp::Mul, a, operand(e->b, a));
    }
    if (e->kind == Ex::Kind::Scalar) { // nobody else has this block
      const Ex*& value = e->block->select[0];
      const Ex* other = shortened(value, scale);
      if (other == value) return e;
      value = other;
      return x_.scalar(e->block);
    }
    return e;
  }
  /// With a string, which is the left side if `swapped`.
  const Ex* compareWith(BinaryOp op, const Ex* a, std::string_view s, bool swapped, const ast::Expr* at) {
    if (a->isNull) return x_.null(typeOf<bool>());
    if (options_.literals && a->kind != Ex::Kind::Constant && (a->type.kind == Kind::Date || a->type.kind == Kind::Enum)) return compareWithParameter(op, a, literal(Argument(s)), swapped, at);
    if (a->type.kind == Kind::Date) {
      const Ex* k = x_.constant(a->type, day(s, at));
      return swapped ? x_.binary(op, k, a) : x_.binary(op, a, k);
    }
    const auto negated = [&](const Ex* e) { return x_.unary(UnaryOp::Not, e); };
    if (a->type.kind == Kind::Text) {
      using Test = TextFilter::Test;
      const auto test = [&](Test t) { return x_.test(a, t, LikePattern::exactly(s)); };
      switch (op) {
      case BinaryOp::Equal: return test(Test::Like);
      case BinaryOp::NotEqual: return negated(test(Test::Like));
      case BinaryOp::Less: return swapped ? negated(test(Test::LessEqual)) : test(Test::Less);
      default: return swapped ? negated(test(Test::Less)) : test(Test::LessEqual);
      }
    }
    if (a->type.kind != Kind::Enum) fail(at, std::format("a {} cannot be compared with a string", describe(a)));
    const uint64_t below = a->type.names->lowerBound(s);
    const bool exists = below < a->type.names->size && a->type.names->at(below) == s;
    const auto position = [&](uint64_t p) { return x_.constant(a->type, static_cast<int64_t>(p)); };
    switch (op) {
    case BinaryOp::Equal:
    case BinaryOp::NotEqual:
      // Without the string the outcome is known, unless it is null.
      if (!exists) return op == BinaryOp::Equal ? x_.binary(BinaryOp::Less, a, position(0)) : x_.binary(BinaryOp::LessEqual, position(0), a);
      return x_.binary(op, a, position(below));
    case BinaryOp::Less: return swapped ? x_.binary(BinaryOp::LessEqual, position(below + exists), a) : x_.binary(BinaryOp::Less, a, position(below));
    default: return swapped ? x_.binary(BinaryOp::LessEqual, position(below), a) : x_.binary(BinaryOp::Less, a, position(below + exists));
    }
  }

  /// Whether `a`, which is a position in a dictionary, is that of a string for which f holds.
  template <class F>
  const Ex* among(const Ex* a, F&& f) {
    const Dictionary& names = *a->type.names;
    if (names.size > 1 << 16) throw SqlError("the dictionary of a column is too large for this test");
    const auto bytes = array<uint8_t>(std::max<uint64_t>(names.size, 1));
    bytes[0] = 0;
    for (uint64_t i = 0; i < names.size; ++i) bytes[i] = f(names.at(i));
    return among(a, 0, bytes);
  }
  /// bytes[a - first] as a condition. One or two intervals are faster than a table.
  const Ex* among(const Ex* a, int64_t first, std::span<const uint8_t> bytes) {
    struct Run {
      size_t begin, end;
    };
    std::array<Run, 2> runs;
    size_t n = 0;
    for (size_t i = 0; i < bytes.size();) {
      if (!bytes[i]) {
        ++i;
        continue;
      }
      const size_t begin = i;
      while (i < bytes.size() && bytes[i]) ++i;
      if (n == runs.size()) return x_.map(a, first, bytes, typeOf<bool>());
      runs[n++] = {begin, i};
    }
    const auto at = [&](size_t i) { return x_.constant(a->type, first + static_cast<int64_t>(i)); };
    const auto within = [&](const Run& r) {
      if (r.end - r.begin == 1) return x_.binary(BinaryOp::Equal, a, at(r.begin));
      return x_.both(x_.binary(BinaryOp::LessEqual, at(r.begin), a), x_.binary(BinaryOp::LessEqual, a, at(r.end - 1)));
    };
    if (n == 0) return x_.binary(BinaryOp::Less, a, x_.constant(a->type, std::min(first, a->lo))); // false, or null
    return n == 1 ? within(runs[0]) : x_.either(within(runs[0]), within(runs[1]));
  }

  const Ex* bindIn(const ast::Expr* e, Scope& scope) {
    const Ex* a = bindAny(e->a, scope);
    if (a->type.kind == Kind::Enum && std::ranges::all_of(e->list, [](const ast::Expr* x) { return x->kind == Node::String; }))
      return among(a, [&](std::string_view s) { return std::ranges::any_of(e->list, [&](const ast::Expr* x) { return x->name == s; }); });

    Exs parts(q_.arena);
    bool known = a->type.kind == Kind::Decimal && !a->isNull && a->hi - static_cast<__int128>(a->lo) < 1 << 16; // and then a table can have all values
    for (const ast::Expr* item : e->list) {
      const Ex* part = compareTo(BinaryOp::Equal, a, item, item, scope);
      known &= part->kind == Ex::Kind::Constant || (part->kind == Ex::Kind::Binary && part->a == a && part->b->kind == Ex::Kind::Constant);
      known &= !part->isNull;
      parts.push_back(part);
    }
    if (known && parts.size() > 2) {
      const auto bytes = array<uint8_t>(static_cast<size_t>(a->hi - a->lo + 1));
      std::ranges::fill(bytes, uint8_t{0});
      for (const Ex* p : parts)
        if (p->kind == Ex::Kind::Binary && p->b->value >= a->lo && p->b->value <= a->hi) bytes[static_cast<size_t>(p->b->value - a->lo)] = 1;
      return among(a, a->lo, bytes);
    }
    const Ex* any = parts[0];
    for (size_t i = 1; i < parts.size(); ++i) any = x_.either(any, parts[i]);
    return any;
  }

  // ---- Strings that only this query has -------------------------------------------------------------

  const Dictionary* namesOf(std::vector<std::string> names) {
    std::ranges::sort(names);
    const auto rest = std::ranges::unique(names);
    names.erase(rest.begin(), rest.end());
    for (const auto& [known, dictionary] : made_)
      if (known == names) return dictionary;
    auto strings = std::make_shared<Strings>(names);
    q_.owners.push_back(strings);
    made_.emplace_back(std::move(names), strings->dictionary());
    return strings->dictionary();
  }
  const Ex* inNames(std::string_view s, const Type& type, const ast::Expr* at) {
    const uint64_t i = type.names->lowerBound(s);
    if (i == type.names->size || type.names->at(i) != s) fail(at, std::format("'{}' is not one of the strings of the other values, which is not supported", s));
    return x_.constant(type, static_cast<int64_t>(i));
  }

  /// Gives all values one type. Those that are null here are strings that are in `literals`.
  void unify(std::span<const Ex*> values, std::span<const ast::Expr* const> literals, const ast::Expr* at) {
    const Ex* typed = nullptr;
    bool doubles = false;
    unsigned scale = 0;
    std::vector<std::string> strings;
    for (size_t i = 0; i < values.size(); ++i) {
      if (!values[i]) {
        strings.emplace_back(literals[i]->name);
      } else if (!values[i]->isNull) {
        if (values[i]->type.kind == Kind::Text) values[i] = q_.ranked(values[i]);
        if (!typed) typed = values[i];
        if (isNumber(typed) != isNumber(values[i]) || (!isNumber(typed) && typed->type.kind != values[i]->type.kind)) fail(at, std::format("the values are a {} and a {}", describe(typed), describe(values[i])));
        doubles |= values[i]->type.kind == Kind::Double;
        scale = std::max<unsigned>(scale, values[i]->type.scale);
      }
    }
    Type type = typed ? typed->type : typeOf<Dec<0>>();
    if (!strings.empty() && typed && typed->type.kind != Kind::Enum) fail(at, std::format("the values are a {} and a string", describe(typed)));
    if (!strings.empty() && !typed) type = {.kind = Kind::Enum, .names = namesOf(strings)};
    if (type.kind == Kind::Enum && typed) {
      const auto fits = [&](const Ex* v) { return !v || v->isNull || v->type == type; };
      const auto isThere = [&](const std::string& s) {
        const uint64_t i = type.names->lowerBound(s);
        return i < type.names->size && type.names->at(i) == s;
      };
      if (!std::ranges::all_of(values, fits) || !std::ranges::all_of(strings, isThere)) { // a dictionary for all of them
        for (const Ex* v : values) {
          if (!v || v->isNull) continue;
          if (strings.size() + v->type.names->size > 1 << 16) fail(at, "there are too many different strings for one dictionary");
          strings.insert(strings.end(), v->type.names->names, v->type.names->names + v->type.names->size);
        }
        type.names = namesOf(strings);
        for (const Ex*& v : values)
          if (v && !v->isNull && v->type != type) v = translated(v, q_.changed(*v->type.names, {StringChange::Kind::Same, type.names}).by, type);
      }
    }
    if (doubles) type = typeOf<double>();
    else if (type.kind == Kind::Decimal) type.scale = static_cast<uint8_t>(scale);
    for (size_t i = 0; i < values.size(); ++i) {
      if (!values[i]) values[i] = inNames(literals[i]->name, type, literals[i]);
      else if (values[i]->isNull) values[i] = x_.null(type);
      else if (doubles) values[i] = x_.toDouble(values[i]);
      else if (type.kind == Kind::Decimal) values[i] = x_.rescale(values[i], scale);
    }
  }

  const Ex* bindCase(const ast::Expr* e, Scope& scope) {
    const size_t n = e->list.size() / 2;
    std::pmr::vector<const Ex*> conditions(q_.arena), values(q_.arena);
    std::pmr::vector<const ast::Expr*> literals(q_.arena);
    for (size_t i = 0; i <= n; ++i) {
      if (i < n) conditions.push_back(e->a ? compare(BinaryOp::Equal, e->a, e->list[2 * i], e->list[2 * i], scope) : bindCondition(e->list[2 * i], scope, true));
      const ast::Expr* value = i < n ? e->list[2 * i + 1] : e->c;
      literals.push_back(value);
      values.push_back(!value ? x_.null(typeOf<Dec<0>>()) : value->kind == Node::String ? nullptr : bindExpr(value, scope));
    }
    unify(values, literals, e);
    const Ex* result = values[n];
    for (size_t i = n; i-- > 0;) result = x_.choose(conditions[i], values[i], result);
    return result;
  }

  const Ex* bindCall(const ast::Expr* e, Scope& scope) {
    const auto arguments = [&](size_t least, size_t most) {
      if (e->list.size() < least || e->list.size() > most) fail(e, std::format("{} has another number of arguments", e->name));
    };
    static constexpr std::array<std::pair<std::string_view, Function>, 5> kAggregates{{{"count", Function::Count}, {"sum", Function::Sum}, {"avg", Function::Average}, {"min", Function::Min}, {"max", Function::Max}}};
    for (const auto& [name, function] : kAggregates) {
      if (e->name != name) continue;
      if (scope.phase != Phase::After) fail(e, "there cannot be an aggregate here");
      if (scope.inAggregate) fail(e, "an aggregate cannot be in another one");
      arguments(function == Function::Count ? 0 : 1, 1);
      scope.hasAggregates = true;
      if (e->list.empty() || e->list[0]->kind == Node::Star) {
        if (function != Function::Count || e->distinct) fail(e, std::format("{}(*) has no meaning", name));
        return x_.aggregate(Function::CountRows, nullptr, false);
      }
      scope.inAggregate = true;
      const Ex* value = bindAny(e->list[0], scope);
      scope.inAggregate = false;
      if ((function == Function::Sum || function == Function::Average) && !isNumber(value)) fail(e, std::format("a {} has no {}", describe(value), name));
      const bool distinct = e->distinct && function != Function::Min && function != Function::Max;
      if (function == Function::Min || function == Function::Max || distinct) value = q_.ranked(value);
      if (function == Function::Count && !distinct && !value->nullable) return x_.aggregate(Function::CountRows, nullptr, false);
      return x_.aggregate(function, value, distinct);
    }
    if (e->distinct) fail(e, std::format("{} cannot have distinct", e->name));
    if (e->name == "coalesce") {
      arguments(1, 100);
      std::pmr::vector<const Ex*> values(q_.arena);
      for (const ast::Expr* a : e->list) values.push_back(a->kind == Node::String ? nullptr : bindExpr(a, scope));
      unify(values, e->list, e);
      const Ex* result = values.back();
      for (size_t i = values.size() - 1; i-- > 0;) result = x_.choose(x_.unary(UnaryOp::IsNull, values[i]), result, values[i]);
      return result;
    }
    if (e->name == "nullif") {
      arguments(2, 2);
      const Ex* a = q_.ranked(bindAny(e->list[0], scope));
      const Ex* same = compareTo(BinaryOp::Equal, a, e->list[1], e, scope);
      return x_.choose(same, x_.null(a->type), a);
    }
    if (e->name == "abs") {
      arguments(1, 1);
      const Ex* a = bindExpr(e->list[0], scope);
      if (!isNumber(a)) fail(e, std::format("a {} has no sign", describe(a)));
      const Ex* zero = x_.constant(a->type, 0);
      return x_.choose(x_.binary(BinaryOp::Less, a, zero), x_.binary(BinaryOp::Sub, zero, a), a);
    }
    if (e->name == "greatest" || e->name == "least") { // nulls do not count
      arguments(1, 100);
      std::pmr::vector<const Ex*> values(q_.arena);
      for (const ast::Expr* a : e->list) values.push_back(a->kind == Node::String ? nullptr : bindExpr(a, scope));
      unify(values, e->list, e);
      const Ex* best = values[0];
      for (const Ex* v : std::span(values).subspan(1)) {
        if (v->isNull) continue;
        const Ex* better = best->isNull ? x_.constant(typeOf<bool>(), 1) : e->name == "least" ? relate(BinaryOp::Less, v, best) : relate(BinaryOp::Less, best, v);
        best = x_.choose(x_.either(x_.unary(UnaryOp::IsNull, best), better), v, best);
      }
      return best;
    }
    if (e->name == "floor") return arguments(1, 1), rounded(UnaryOp::Floor, bindExpr(e->list[0], scope), 0, e);
    if (e->name == "ceil" || e->name == "ceiling") return arguments(1, 1), rounded(UnaryOp::Ceiling, bindExpr(e->list[0], scope), 0, e);
    if (e->name == "round") {
      arguments(1, 2);
      const Ex* digits = e->list.size() == 2 ? bindExpr(e->list[1], scope) : x_.constant(typeOf<Dec<0>>(), 0);
      if (digits->kind != Ex::Kind::Constant || digits->isNull || digits->type != typeOf<Dec<0>>() || digits->value < 0 || digits->value > 18) fail(e, "the number of digits has to be known and from 0 to 18");
      return rounded(UnaryOp::Round, bindExpr(e->list[0], scope), static_cast<unsigned>(digits->value), e);
    }
    if (e->name == "length" || e->name == "char_length" || e->name == "character_length") return arguments(1, 1), changed(bindAny(e->list[0], scope), {StringChange::Kind::Length}, e);
    if (e->name == "lower" || e->name == "upper") return arguments(1, 1), changed(bindAny(e->list[0], scope), {e->name == "lower" ? StringChange::Kind::Lower : StringChange::Kind::Upper}, e);
    if (e->name == "date_trunc") {
      arguments(2, 2);
      const Ex* date = bindExpr(e->list[1], scope);
      if (e->list[0]->kind != Node::String || !std::ranges::contains(kPeriods, e->list[0]->name)) fail(e, "the first value has to be 'day', 'week', 'month', 'quarter' or 'year'");
      if (date->type.kind != Kind::Date) fail(e, std::format("a {} is not a date", describe(date)));
      return ofDays(date, date->type, e, [&](std::chrono::sys_days d) { return int64_t{(startOf(e->list[0]->name, d) - kFirstDay).count()}; });
    }
    if (e->name == "year" || e->name == "month" || e->name == "day") return arguments(1, 1), partOfDate(e->name, bindExpr(e->list[0], scope), e);
    if (e->name == "substring" || e->name == "substr") {
      arguments(2, 3);
      const auto position = [&](size_t i) {
        const Ex* k = bindExpr(e->list[i], scope);
        if (k->kind != Ex::Kind::Constant || k->isNull || k->type != typeOf<Dec<0>>() || k->value < (i == 1) || k->value > INT32_MAX) fail(e->list[i], "the position and the length have to be numbers that are known, and the first position is 1");
        return static_cast<size_t>(k->value);
      };
      const size_t from = position(1) - 1, length = e->list.size() == 3 ? position(2) : std::string_view::npos;
      const Ex* a = bindAny(e->list[0], scope);
      if (!isString(a)) fail(e, std::format("there is no part of a {}", describe(a)));
      return substring(a, from, length, e);
    }
    fail(e, std::format("there is no function {}", e->name));
  }

  const Ex* substring(const Ex* a, size_t from, size_t length, const ast::Expr* at) {
    if (a->type.kind == Kind::Text) return q_.partOf(a, static_cast<uint32_t>(std::min<size_t>(from, INT32_MAX)), static_cast<uint32_t>(std::min<size_t>(length, INT32_MAX)));
    return changed(a, {.kind = StringChange::Kind::Part, .from = static_cast<uint32_t>(std::min<size_t>(from, INT32_MAX)), .length = static_cast<uint32_t>(std::min<size_t>(length, INT32_MAX))}, at);
  }
  /// What another function makes of a string.
  const Ex* changed(const Ex* a, const StringChange& change, const ast::Expr* at) {
    if (!isString(a)) fail(at, std::format("a {} is not a string", describe(a)));
    a = q_.ranked(a);
    try {
      const Query::Change& c = q_.changed(*a->type.names, change);
      return translated(a, c.by, c.result ? Type{.kind = Kind::Enum, .names = c.result} : typeOf<Dec<0>>());
    } catch (const std::runtime_error& e) {
      fail(at, e.what());
    }
  }

  /// f(day) for each day that the date can be.
  template <class F>
  const Ex* ofDays(const Ex* date, Type type, const ast::Expr* at, F&& f) {
    if (date->isNull) return x_.null(type);
    if (static_cast<__int128>(date->hi) - date->lo >= 1 << 16) fail(at, "the dates are too far from each other for this");
    std::vector<int64_t> results;
    for (int64_t day = date->lo; day <= date->hi; ++day) results.push_back(f(kFirstDay + std::chrono::days{day}));
    const auto [lo, hi] = std::ranges::minmax(results);
    const int64_t base = lo >= 0 && hi <= UINT8_MAX ? 0 : lo;
    const auto numbers = std::make_shared<std::vector<uint32_t>>(1);
    for (int64_t r : results) numbers->push_back(static_cast<uint32_t>(r - base));
    q_.owners.push_back(numbers);
    return translated(date, new (q_.arena->allocate(sizeof(plan::Translation), alignof(plan::Translation))) plan::Translation{.first = date->lo, .numbers = *numbers, .largest = static_cast<uint32_t>(hi - base), .base = base}, type);
  }
  const Ex* shifted(const Ex* date, int32_t months, int32_t days, const ast::Expr* at) {
    return ofDays(date, date->type, at, [&](std::chrono::sys_days day) { return addToDay((day - kFirstDay).count(), months, days); });
  }

  const Ex* partOfDate(std::string_view part, const Ex* date, const ast::Expr* at) {
    if (date->type.kind != Kind::Date) fail(at, std::format("a {} has no {}", describe(date), part));
    if (part == "year") return x_.unary(UnaryOp::Year, date);
    using namespace std::chrono;
    const auto with = [&](auto&& f) { return ofDays(date, typeOf<Dec<0>>(), at, [&](sys_days d) { return int64_t{f(d, year_month_day(d))}; }); };
    if (part == "month") return with([](sys_days, year_month_day d) { return static_cast<unsigned>(d.month()); });
    if (part == "day") return with([](sys_days, year_month_day d) { return static_cast<unsigned>(d.day()); });
    if (part == "quarter") return with([](sys_days, year_month_day d) { return (static_cast<unsigned>(d.month()) + 2) / 3; });
    if (part == "dow" || part == "dayofweek") return with([](sys_days d, year_month_day) { return weekday(d).c_encoding(); });
    if (part == "isodow") return with([](sys_days d, year_month_day) { return weekday(d).iso_encoding(); });
    if (part == "doy" || part == "dayofyear") return with([](sys_days d, year_month_day ymd) { return (d - sys_days(ymd.year() / 1 / 1)).count() + 1; });
    if (part == "week") return with([](sys_days d, year_month_day) { // the one to which its Thursday belongs
      const sys_days thursday = startOf("week", d) + days(3);
      return (thursday - sys_days(year_month_day(thursday).year() / 1 / 1)).count() / 7 + 1;
    });
    fail(at, std::format("there is no part {} of a date", part));
  }
  static constexpr std::array<std::string_view, 5> kPeriods{"day", "week", "month", "quarter", "year"};
  /// The first day of the period with this one.
  static std::chrono::sys_days startOf(std::string_view period, std::chrono::sys_days day) {
    using namespace std::chrono;
    const year_month_day d(day);
    if (period == "day") return day;
    if (period == "week") return day - days(weekday(day).iso_encoding() - 1);
    const unsigned m = static_cast<unsigned>(d.month());
    return d.year() / (period == "month" ? m : period == "quarter" ? (m - 1) / 3 * 3 + 1 : 1) / 1;
  }

  /// A number without digits behind the point, or with `digits` of them.
  const Ex* rounded(UnaryOp op, const Ex* a, unsigned digits, const ast::Expr* at) {
    if (!isNumber(a)) fail(at, std::format("a {} cannot be rounded", describe(a)));
    if (a->isNull) return x_.null({.kind = Kind::Decimal, .scale = static_cast<uint8_t>(digits)});
    if (a->type.kind == Kind::Decimal) {
      if (a->type.scale <= digits) return a;
      // These digits go in front of the point for a while.
      const auto with = [&](const Ex* e, int64_t factor, unsigned scale) { return digits ? x_.binary(BinaryOp::Mul, e, x_.constant({.kind = Kind::Decimal, .scale = static_cast<uint8_t>(scale)}, factor)) : e; };
      a = with(a, x_.rescale(x_.constant(typeOf<Dec<0>>(), 1), digits)->value, 0);
      constexpr int64_t kExact = int64_t{1} << 53; // below it, no double is on the wrong side of a whole number
      if (a->lo < -kExact || a->hi > kExact) fail(at, "the number can have too many digits to be rounded");
      return with(x_.unary(op, x_.toDouble(a), 0), 1, digits);
    }
    return x_.unary(op, x_.toDouble(a), digits);
  }

  const Ex* bindCast(const ast::Expr* e, Scope& scope) {
    const Type& to = e->type;
    if (e->a->kind == Node::String && to.kind == Kind::Date) return x_.constant(to, day(e->a->name, e->a));
    if (e->a->kind == Node::Parameter) return typedParameter(e->a, to, e->amount, e);
    const Ex* a = bindAny(e->a, scope);
    if (a->isNull) return x_.null(to.kind == Kind::Text ? Type{.kind = Kind::Enum, .names = namesOf({""})} : to);
    if (a->type == to || (to.kind == Kind::Text && isString(a))) return a;
    if (isNumber(a) && to.kind == Kind::Double) return x_.toDouble(a);
    if (a->type.kind == Kind::Decimal && to.kind == Kind::Decimal) {
      if (to.scale >= a->type.scale) return x_.rescale(a, to.scale);
      int64_t unit = 1;
      for (unsigned s = to.scale; s < a->type.scale; ++s) unit *= 10;
      if (a->kind == Ex::Kind::Constant && a->value % unit == 0) return x_.constant(to, a->value / unit);
      fail(e, "rounding is not supported");
    }
    fail(e, std::format("a {} cannot become a {}", describe(a), to.kind == Kind::Text ? "string" : toString(to)));
  }

  // ---- Simpler conditions ---------------------------------------------------------------------------

  /// (a and b) or (a and c) as a and (b or c), so that a can be a join or a filter.
  const Ex* factored(const Ex* e) {
    if (e->kind != Ex::Kind::Binary || e->binary != BinaryOp::Or) return e;
    std::pmr::vector<Exs> choices(q_.arena);
    forEachPart(BinaryOp::Or, e, [&](const Ex* choice) {
      Exs& parts = choices.emplace_back(Exs(q_.arena));
      forEachPart(BinaryOp::And, choice, [&](const Ex* part) { addOnce(parts, part); });
    });
    Exs common(q_.arena);
    for (const Ex* part : choices[0])
      if (std::ranges::all_of(choices, [&](const Exs& parts) { return std::ranges::contains(parts, part); })) common.push_back(part);
    if (common.empty()) return e;
    const Ex* rest = nullptr;
    for (const Exs& parts : choices) {
      const Ex* choice = x_.constant(typeOf<bool>(), 1);
      for (const Ex* part : parts)
        if (!std::ranges::contains(common, part)) choice = x_.both(choice, part);
      rest = rest ? x_.either(rest, choice) : choice;
    }
    for (const Ex* part : common) rest = x_.both(part, rest);
    return rest;
  }

  /// What a condition says about one relation: of (a and b) or (c and d), with a and c about the relation, a or c.
  const Ex* impliedFor(const Ex* e, uint64_t relation) {
    if (!(e->uses & ~relation)) return e->uses ? e : nullptr;
    if (e->kind != Ex::Kind::Binary || (e->binary != BinaryOp::And && e->binary != BinaryOp::Or)) return nullptr;
    const Ex *a = impliedFor(e->a, relation), *b = impliedFor(e->b, relation);
    if (e->binary == BinaryOp::Or) return a && b ? x_.either(a, b) : nullptr;
    return a && b ? x_.both(a, b) : a ? a : b;
  }

  /// Whether the value is null if all columns of the relation are.
  static bool isNullWith(const Ex* e, uint64_t relation) {
    switch (e->kind) {
    case Ex::Kind::Constant: return e->isNull;
    case Ex::Kind::Column: return uint64_t{1} << e->relation == relation && e->column != Ex::kFound;
    case Ex::Kind::Binary: return e->binary < BinaryOp::And && (isNullWith(e->a, relation) || isNullWith(e->b, relation));
    case Ex::Kind::Unary: return e->unary != UnaryOp::IsNull && isNullWith(e->a, relation);
    case Ex::Kind::Map:
    case Ex::Kind::Translated:
    case Ex::Kind::Test: return isNullWith(e->a, relation);
    default: return false;
    }
  }
  /// Whether the condition does not hold then.
  static bool rejects(const Ex* e, uint64_t relation) {
    if (e->kind == Ex::Kind::Binary && e->binary == BinaryOp::And) return rejects(e->a, relation) || rejects(e->b, relation);
    if (e->kind == Ex::Kind::Binary && e->binary == BinaryOp::Or) return rejects(e->a, relation) && rejects(e->b, relation);
    return isNullWith(e, relation);
  }

  void simplify(Block& block) {
    // An outer join whose rows without a partner are dropped is an inner join.
    for (bool again = true; std::exchange(again, false);)
      for (Relation* r : block.relations) {
        if (r->join != Join::Outer || r->single || std::ranges::none_of(block.where, [&](const Ex* e) { return rejects(e, r->bit()); })) continue;
        r->join = Join::Inner;
        for (const Ex* e : r->on) addOnce(block.where, e);
        r->on.clear();
        again = true;
      }
    const size_t n = block.where.size();
    for (size_t i = 0; i < n; ++i) {
      const Ex* e = block.where[i];
      if (e->kind != Ex::Kind::Binary || e->binary != BinaryOp::Or || std::popcount(e->uses) < 2) continue;
      for (const Relation* r : block.relations)
        if (r->join == Join::Inner && e->uses & r->bit())
          if (const Ex* implied = impliedFor(e, r->bit())) addOnce(block.where, implied);
    }
  }

  Query& q_;
  Expressions& x_;
  std::string_view text_;
  const Catalog& catalog_;
  const BindOptions& options_;
  bool nullIsFalse_ = false; // for the next call of bindExpr
  uint64_t columnsSeen_ = 0; // how often a column was mentioned so far
  std::vector<std::pair<std::vector<std::string>, const Dictionary*>> made_;
};

} // namespace

void bind(Query& query, std::string_view text, const ast::Select* select, const Catalog& catalog, const BindOptions& options) { query.root = Binder(query, text, catalog, options).bind(select); }

} // namespace umb::sql
