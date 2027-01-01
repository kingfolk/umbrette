#pragma once
// What a SQL text says, before anybody has looked up a name. All nodes lie in the arena of the query, and names point
// into the text or into the arena.
#include <cstdint>
#include <memory_resource>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#include "umb/type.h"

namespace umb::sql {

/// The text is wrong, or it is right but we cannot do it.
struct SqlError : std::runtime_error {
  using std::runtime_error::runtime_error;
};
/// "line 2, column 5: ..."
[[noreturn]] void failAt(std::string_view text, uint32_t position, const std::string& what);

namespace ast {

struct Select;

struct Expr {
  enum class Kind : uint8_t {
    Column,   // [qualifier.]name
    Star,     // [qualifier.]*
    Number,   // `name` as it was written
    String,   // `name` without quotes
    Date,     // date '...'
    Interval, // `name` is the unit and `amount` how many
    Bool,     // `amount`
    Null,
    Parameter, // number `amount`, from 0
    Not,      // a
    Minus,    // -a
    Binary,   // a op b
    Between,  // a [not] between b and c
    In,       // a [not] in (list) or (query)
    Like,     // a [not] like b
    IsNull,   // a is [not] null
    Case,     // list: condition, value, condition, value ...; c = else, if there is one; a = what it compares, perhaps
    Call,     // name([distinct] list)
    Cast,     // a as `type`, which has `amount` digits if it is a decimal
    Extract,  // `name` is the field of a
    Exists,   // [not] exists (query)
    Scalar,   // (query)
  };
  enum class Op : uint8_t { Add, Sub, Mul, Div, Less, LessEqual, Greater, GreaterEqual, Equal, NotEqual, And, Or };
  Kind kind;
  Op op = Op::Add;
  bool negated = false;
  bool distinct = false;
  uint32_t position = 0; // in the text, for messages
  std::string_view qualifier = {}, name = {};
  int64_t amount = 0;
  const Expr *a = nullptr, *b = nullptr, *c = nullptr;
  std::span<const Expr* const> list = {};
  const Select* query = nullptr;
  Type type = {};
};

/// What stands between FROM and WHERE: a table, a query or a join.
struct TableRef {
  enum class Kind : uint8_t { Table, Query, Inner, Left, Cross };
  Kind kind;
  uint32_t position = 0;
  std::string_view name = {}; // of the table
  std::string_view alias = {};
  std::span<const std::string_view> columns = {}; // new names for its columns
  const Select* query = nullptr;
  const TableRef *left = nullptr, *right = nullptr;
  const Expr* on = nullptr;
  std::span<const std::string_view> usingColumns = {};
};

struct Item {
  const Expr* value;
  std::string_view alias = {};
};
struct Order {
  const Expr* value;
  bool descending = false;
  bool nullsFirst = false;
};
struct With {
  std::string_view name;
  std::span<const std::string_view> columns;
  const Select* query;
};
struct Select {
  uint32_t position = 0;
  std::span<const With> with = {};
  bool distinct = false;
  std::span<const Item> items = {};
  std::span<const TableRef* const> from = {};
  const Expr* where = nullptr;
  std::span<const Expr* const> groupBy = {};
  bool groupByAll = false; // by all items that have no aggregate
  const Expr* having = nullptr;
  std::span<const Order> orderBy = {};
  bool orderByAll = false;
  const Expr *limit = nullptr, *offset = nullptr;
};

struct ColumnDefinition {
  std::string_view name;
  Type type;
  bool notNull = false, unique = false;
};
struct CreateTable {
  std::string_view name;
  std::span<const ColumnDefinition> columns;
  std::span<const std::span<const std::string_view>> keys; // of more than one column
};

} // namespace ast

/// The text up to the first semicolon that is not in quotes or a comment, or all of it, and takes it off `text`.
std::string_view takeStatement(std::string_view& text);
/// A query, with or without a semicolon. Throws SqlError. The text has to live as long as the tree.
const ast::Select* parseQuery(std::string_view text, std::pmr::memory_resource* arena);
/// create table name (column type [not null] [unique | primary key], ..., [unique | primary key (columns)])
const ast::CreateTable* parseCreateTable(std::string_view text, std::pmr::memory_resource* arena);

} // namespace umb::sql
