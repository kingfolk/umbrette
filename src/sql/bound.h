#pragma once
// A query after all names are looked up: what it means, but not how to compute it.
//
// It consists of blocks. Each takes the rows of some relations, which are joined in an order that nobody has chosen yet,
// keeps some, perhaps groups them, and computes values. A relation is a table or the result of another block. Subqueries
// in conditions become relations as well, with a kind of join that says what they are for. Relations have numbers that
// are different in the whole query, so an expression can move from one block to another without a change.
#include <array>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "sql/ast.h"
#include "sql/parameters.h"
#include "umb/catalog.h"
#include "umb/plan.h"

namespace umb::sql {

using plan::BinaryOp, plan::Function, plan::Join, plan::UnaryOp;

struct Block;

/// An expression. Equal ones are the same object, so comparing pointers is enough, and none ever changes. Numbers are
/// decimals, also those of rows, unless they are doubles.
struct Ex {
  enum class Kind : uint8_t {
    Constant,
    Column,    // `column` of a relation
    Binary,    // a op b
    Unary,     // op a, `column` is the amount
    Case,      // if a then b else c
    Map,       // bytes[a - first]; null outside
    Translated, // what `translation` makes of a
    Test,      // whether the text a passes `pattern`
    Aggregate, // function(a) over the rows of a group
    Scalar,    // the only row of `block`, which has one column
    Parameter, // `column` is its position in Query::slots
  };
  /// For `column`: whether a relation with Join::Mark has a partner.
  static constexpr uint32_t kFound = UINT32_MAX;

  Kind kind;
  BinaryOp binary = BinaryOp::Add;
  UnaryOp unary = UnaryOp::Not;
  Function function = Function::CountRows;
  bool nullable = false;
  bool isNull = false;    // a constant
  bool distinct = false;  // an aggregate that counts equal values once
  bool aggregates = false; // there is an aggregate in it
  Type type = {};
  uint32_t relation = 0, column = 0;
  const Ex *a = nullptr, *b = nullptr, *c = nullptr;
  uint64_t uses = 0;                   // the relations whose columns are in it, one bit each
  int64_t value = 0;                   // of a constant; the first value of a map
  std::span<const uint8_t> bytes = {}; // of a map
  const plan::TextPattern* pattern = nullptr;
  const plan::Translation* translation = nullptr;
  Block* block = nullptr;
  int64_t lo = INT64_MIN, hi = INT64_MAX; // between these is every value that is not null, if it is no double
  plan::Reals reals = {};                 // and if it is one
  uint32_t number = 0; // counted from 0, for tables with one entry for each expression
};

struct Relation {
  uint32_t id;
  std::string_view name; // for people
  Join join = Join::Inner; // how it joins with all before it that `on` refers to
  bool single = false;     // there can only be one partner, or the query fails
  uint32_t table = UINT32_MAX; // position in Query::tables, or
  Block* block = nullptr;      // the block with the rows. Two relations can have the same one
  std::pmr::vector<const Ex*> on; // all have to hold. Empty for an inner join, where `where` of the block has all conditions
  uint64_t bit() const { return uint64_t{1} << id; }
};

struct Sort {
  const Ex* value;
  bool descending, nullsFirst;
};

/// In this order: joins and filters; groups; `having`; `select`; `distinct`; order and limit.
struct Block {
  explicit Block(std::pmr::memory_resource* arena) : relations(arena), where(arena), groupBy(arena), keys(arena), unique(arena), having(arena), select(arena), names(arena), orderBy(arena) {}

  std::pmr::vector<Relation*> relations;
  uint64_t ids = 0; // one bit for each of these
  std::pmr::vector<const Ex*> where;
  bool groups = false; // there is a GROUP BY or an aggregate. Then all after `where` consists of aggregates and of values that are the same in a group
  std::pmr::vector<const Ex*> groupBy;
  std::pmr::vector<const Ex*> keys; // those of them from which the others follow
  std::pmr::vector<const Ex*> unique; // values that no two rows have in common, if the planner knows some apart from `keys`
  std::pmr::vector<const Ex*> having;
  std::pmr::vector<const Ex*> select;
  std::pmr::vector<std::string_view> names; // of these
  bool distinct = false;
  std::pmr::vector<Sort> orderBy;
  uint64_t limit = UINT64_MAX, offset = 0;

  /// Only joins, filters and values.
  bool isPlain() const { return !groups && !distinct && limit == UINT64_MAX && offset == 0; }
};

/// Makes expressions of types that fit, and computes what is known already.
class Expressions {
public:
  explicit Expressions(std::pmr::memory_resource* arena) : arena_(arena), all_(arena), slots_(arena), patterns_(arena) {
    all_.reserve(128);
    slots_.resize(256);
  }
  ~Expressions() {
    for (plan::TextPattern* p : patterns_) std::destroy_at(p); // they have memory of their own
  }
  Expressions(const Expressions&) = delete;

  const Ex* constant(Type type, int64_t value);
  const Ex* null(Type type);
  const Ex* column(uint32_t relation, uint32_t column, Type type, bool nullable, int64_t lo, int64_t hi);
  const Ex* binary(BinaryOp op, const Ex* a, const Ex* b);
  const Ex* both(const Ex* a, const Ex* b) { return binary(BinaryOp::And, a, b); }
  const Ex* either(const Ex* a, const Ex* b) { return binary(BinaryOp::Or, a, b); }
  const Ex* unary(UnaryOp op, const Ex* a, uint32_t amount = 0);
  const Ex* choose(const Ex* condition, const Ex* then, const Ex* otherwise);
  const Ex* map(const Ex* value, int64_t first, std::span<const uint8_t> bytes, Type type);
  const Ex* translated(const Ex* value, const plan::Translation* by, Type type);
  const Ex* test(const Ex* text, TextFilter::Test test, LikePattern pattern);
  const Ex* aggregate(Function function, const Ex* value, bool distinct);
  const Ex* scalar(Block* block);
  const Ex* parameter(uint32_t position, const Slot& slot);

  /// A decimal with this many digits behind the point.
  const Ex* rescale(const Ex* decimal, unsigned scale);
  const Ex* toDouble(const Ex* number);

  /// The same with other operands: f(x) is what x becomes, or null if that is the same with its operands replaced.
  template <class F>
  const Ex* replace(const Ex* e, F&& f) {
    if (const Ex* other = f(e)) return other;
    const Ex* a = e->a ? replace(e->a, f) : nullptr;
    const Ex* b = e->b ? replace(e->b, f) : nullptr;
    const Ex* c = e->c ? replace(e->c, f) : nullptr;
    return a == e->a && b == e->b && c == e->c ? e : with(e, a, b, c);
  }
  /// `e` with other operands of the same types.
  const Ex* with(const Ex* e, const Ex* a, const Ex* b, const Ex* c);

  uint32_t count() const { return static_cast<uint32_t>(all_.size()); }
  std::span<const Ex* const> all() const { return all_; }

private:
  const Ex* intern(Ex e);
  struct Entry {
    uint32_t hash = 0;
    const Ex* e = nullptr;
  };
  std::pmr::memory_resource* arena_;
  std::pmr::vector<const Ex*> all_;
  std::pmr::vector<Entry> slots_;
  std::pmr::vector<plan::TextPattern*> patterns_;
};

/// Calls f(e) for each part of an expression that is joined by And, or by Or.
template <class F>
void forEachPart(BinaryOp op, const Ex* e, F&& f) {
  if (e->kind == Ex::Kind::Binary && e->binary == op) forEachPart(op, e->a, f), forEachPart(op, e->b, f);
  else f(e);
}

struct Query {
  explicit Query(std::pmr::memory_resource* arena) : arena(arena), expressions(arena), tables(arena), relations(arena), owners(arena), slots(arena), expected(arena), changes_(arena) {}

  std::pmr::memory_resource* arena;
  Expressions expressions;
  std::pmr::vector<PinnedTable> tables; // each only once
  std::pmr::vector<Relation*> relations; // by number
  std::pmr::vector<std::shared_ptr<const void>> owners; // of dictionaries that only this query has
  Block* root = nullptr;
  std::pmr::vector<Slot> slots;  // what the code gets for the parameters, each only once
  std::pmr::vector<plan::ParameterValue> expected; // what these probably are, or empty if nobody knows
  uint32_t parameters = 0;       // how many values the query needs

  Relation* addRelation(Block* block);
  /// A column of texts as one that can be compared with others and grouped.
  const Ex* ranked(const Ex* text);
  /// The `length` characters from position `from` on, also of a column of texts.
  const Ex* partOf(const Ex* text, uint32_t from, uint32_t length);

  /// What the strings of a dictionary become.
  struct Change {
    const Dictionary* names;
    StringChange change;
    const plan::Translation* by;
    const Dictionary* result; // or null if that are numbers
  };
  const Change& changed(const Dictionary& names, const StringChange& change);

  /// Some rows of a column, or null if it is not one of a table or has doubles.
  const std::shared_ptr<const ColumnSample>& sampleOf(const Ex* e) const;

  /// Calls f(columns) for sets of columns that are different in each row of the relation.
  void forEachUnique(const Relation& r, const std::function<void(std::span<const Ex* const>)>& f);
  /// What is the same in all rows that have the same values for `keys`: relations, if it is always the same row of them.
  uint64_t determinedBy(const Block& block, std::span<const Ex* const> keys);
  /// The values of GROUP BY without those that follow from others.
  std::pmr::vector<const Ex*> neededKeys(const Block& block);

private:
  const Ex* numbered(const Ex* text, const std::function<uint32_t(const Table&, uint32_t)>& columnFor);
  std::shared_ptr<const Table> tableWith(const Dictionary& names) const;
  std::pmr::list<Change> changes_;
};
/// Whether a hash table can have it as a key.
inline bool canBeKey(const Ex* e) { return e->type.kind != Type::Kind::Double && e->type.kind != Type::Kind::Text; }
/// Whether the value can be computed from these.
bool isMadeOf(std::span<const Ex* const> keys, const Ex* e);
inline bool isEquality(const Ex* e) { return e->kind == Ex::Kind::Binary && e->binary == BinaryOp::Equal; }

/// What becomes of the parameters in a query.
struct BindOptions {
  const std::vector<Argument>* constants = nullptr; // are put in their place, as if they were in the text
  std::vector<Argument>* literals = nullptr;        // gets the values that others are compared with, which become parameters as well
};
/// The first number of a parameter that is a literal.
constexpr uint32_t kLiterals = 1 << 16;

/// Throws SqlError.
void bind(Query& query, std::string_view text, const ast::Select* select, const Catalog& catalog, const BindOptions& options = {});

} // namespace umb::sql
