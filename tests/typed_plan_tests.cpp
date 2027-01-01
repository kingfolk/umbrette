// Random plans over tables whose schemas exist only while the tests run, with nulls, signs, doubles and text, against an
// interpreter that follows plan.h row by row.
#include <algorithm>
#include <bit>
#include <cmath>
#include <csignal>
#include <cstring>
#include <deque>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <random>
#include <span>
#include <unordered_map>
#include <vector>

#include <unistd.h>

#include "check.h"
#include "umb/compiled_plan.h"
#include "umb/memory.h"

using namespace umb;
using namespace umb::plan;

namespace {

using plan::Aggregate, plan::Column, plan::Filter, plan::Function, plan::HashProbe, plan::Scan;
using Kind = Type::Kind;
using Int = __int128;

constexpr Type decimal(uint8_t scale) { return {.kind = Kind::Decimal, .scale = scale}; }
constexpr Type kDate{.kind = Kind::Date}, kBool{.kind = Kind::Bool}, kDouble{.kind = Kind::Double};
constexpr std::array<std::string_view, 5> kColors{"blue", "green", "red", "white", "yellow"};
constexpr Dictionary kColorNames{kColors.data(), kColors.size()};
constexpr Type kColor{.kind = Kind::Enum, .names = &kColorNames};

// ---- Data -----------------------------------------------------------------------------------------

struct Cell {
  bool null = true;
  Int number = 0; // for text, the number of the row
  double real = 0;
  bool operator==(const Cell&) const = default;
};

class TestTable {
public:
  explicit TestTable(const char* name, uint64_t rows) : name_(name), rows_(rows) {}
  TestTable(const TestTable&) = delete;

  /// Values of `type` from [lo, hi].
  uint32_t add(const char* name, Type type, int64_t lo, int64_t hi, bool nullable, const std::function<std::optional<int64_t>(uint64_t)>& value, bool unique = false) {
    ColumnSchema c{.name = name, .type = type, .bytes = 8, .min = 0, .max = 0, .base = nullable ? lo - 1 : std::min<int64_t>(lo, 0), .nullable = nullable, .unique = unique};
    if (type.kind == Kind::Double) c.base = nullable ? -1 : 0;
    c.min = nullable ? 0 : static_cast<uint64_t>(lo) - static_cast<uint64_t>(c.base), c.max = static_cast<uint64_t>(hi) - static_cast<uint64_t>(c.base);
    if (type.kind == Kind::Double) c.min = 0, c.max = UINT64_MAX;
    c.bytes = c.max <= UINT8_MAX ? 1 : c.max <= UINT16_MAX ? 2 : c.max <= UINT32_MAX ? 4 : 8;
    std::vector<std::byte> bytes(rows_ * c.bytes + 1);
    auto& cells = cells_.emplace_back();
    for (uint64_t i = 0; i < rows_; ++i) {
      const auto v = nullable && !value ? std::nullopt : value(i);
      uint64_t stored = 0;
      Cell cell;
      if (v) {
        cell.null = false;
        if (type.kind == Kind::Double) cell.real = static_cast<double>(*v) / 8, stored = std::bit_cast<uint64_t>(cell.real) - static_cast<uint64_t>(c.base);
        else cell.number = *v, stored = static_cast<uint64_t>(*v) - static_cast<uint64_t>(c.base);
      }
      std::memcpy(bytes.data() + i * c.bytes, &stored, c.bytes);
      cells.push_back(cell);
    }
    return append(c, std::move(bytes));
  }
  uint32_t addText(const char* name, bool nullable, const std::function<std::optional<std::string>(uint64_t)>& value) {
    ColumnSchema c{.name = name, .type = {.kind = Kind::Text}, .bytes = 0, .min = 0, .max = 0, .nullable = nullable};
    std::string text;
    std::vector<uint32_t> begins;
    std::vector<std::byte> valid(rows_ + 1);
    auto& cells = cells_.emplace_back();
    auto& strings = strings_[static_cast<uint32_t>(columns_.size())];
    const size_t head = (rows_ + 1) * sizeof(uint32_t);
    for (uint64_t i = 0; i < rows_; ++i) {
      const auto s = value(i);
      begins.push_back(static_cast<uint32_t>(head + text.size()));
      text += s.value_or("");
      valid[i] = std::byte{s.has_value()};
      cells.push_back({.null = !s, .number = s ? Int{i} : 0});
      strings.push_back(s.value_or(""));
    }
    begins.push_back(static_cast<uint32_t>(head + text.size()));
    std::vector<std::byte> bytes(head + text.size() + kTextPadding);
    std::memcpy(bytes.data(), begins.data(), head);
    std::memcpy(bytes.data() + head, text.data(), text.size());
    c.validity = static_cast<uint16_t>(columns_.size() + 1);
    const uint32_t column = append(c, std::move(bytes));
    cells_.emplace_back(rows_, Cell{});
    append({.name = "", .type = kBool, .bytes = 1, .min = 0, .max = 1}, std::move(valid));
    return column;
  }

  TableData data() {
    schema_ = {name_, columns_};
    return {pointers_.data(), rows_, &schema_};
  }
  uint64_t rows() const { return rows_; }
  Cell cell(uint32_t column, uint64_t row) const { return cells_[column][row]; }
  const ColumnSchema& column(uint32_t c) const { return columns_[c]; }
  uint32_t columns() const { return static_cast<uint32_t>(columns_.size()); }
  const std::string& text(uint32_t column, uint64_t row) const { return strings_.at(column)[row]; }
  /// The first row that has this text, or -1.
  int64_t find(uint32_t column, std::string_view text) const {
    auto& rows = firstRows_[column];
    if (rows.empty())
      for (uint64_t row = 0; row < rows_; ++row) rows.try_emplace(this->text(column, row), row);
    const auto at = rows.find(text);
    return at == rows.end() ? -1 : static_cast<int64_t>(at->second);
  }

private:
  uint32_t append(const ColumnSchema& c, std::vector<std::byte> bytes) {
    columns_.push_back(c);
    data_.push_back(std::move(bytes));
    pointers_.push_back(data_.back().data());
    return static_cast<uint32_t>(columns_.size() - 1);
  }
  const char* name_;
  uint64_t rows_;
  TableSchema schema_{};
  std::vector<ColumnSchema> columns_;
  std::vector<std::vector<std::byte>> data_;
  std::vector<const void*> pointers_;
  std::vector<std::vector<Cell>> cells_;
  std::map<uint32_t, std::vector<std::string>> strings_;
  mutable std::map<uint32_t, std::unordered_map<std::string_view, uint64_t>> firstRows_;
};

/// Three tables that refer to each other by keys with few values, so that most have several partners.
struct TestData {
  std::vector<std::unique_ptr<TestTable>> tables;

  TestData(std::array<uint64_t, 3> rows, uint64_t seed) {
    std::mt19937_64 rng(seed);
    for (uint64_t n : rows) {
      const auto some = [&](int64_t lo, int64_t hi, unsigned nulls) {
        return [&rng, lo, hi, nulls](uint64_t) -> std::optional<int64_t> {
          if (nulls && rng() % nulls == 0) return {};
          return lo + static_cast<int64_t>(rng() % (static_cast<uint64_t>(hi) - static_cast<uint64_t>(lo) + 1));
        };
      };
      TestTable& t = *tables.emplace_back(std::make_unique<TestTable>(std::array{"a", "b", "c"}[tables.size()], n));
      t.add("id", decimal(0), 1, static_cast<int64_t>(n) * 3 + 1, false, [](uint64_t i) { return static_cast<int64_t>(i) * 3 + 1; }, true);
      t.add("k", decimal(0), 0, 40, false, some(0, 40, 0));
      t.add("kn", decimal(0), -5, 30, true, some(-5, 30, 6));
      t.add("kwide", decimal(0), -3'000'000'000, 3'000'000'000, true, [&rng](uint64_t) -> std::optional<int64_t> {
        if (rng() % 7 == 0) return {};
        return (static_cast<int64_t>(rng() % 21) - 10) * 300'000'000;
      });
      t.add("small", decimal(0), 0, 3, false, some(0, 3, 0));
      t.add("price", decimal(2), 0, 1'000'000, false, some(0, 1'000'000, 0));
      t.add("change", decimal(2), -5000, 5000, true, some(-5000, 5000, 5));
      t.add("rate", decimal(4), -10'000, 10'000, false, some(-10'000, 10'000, 0));
      t.add("huge", decimal(2), -INT64_MAX, INT64_MAX, true, [&rng](uint64_t) -> std::optional<int64_t> { // the range says nothing
        if (rng() % 4 == 0) return {};
        return static_cast<int64_t>(rng() % 2'000'001) - 1'000'000;
      });
      t.add("day", kDate, -400, 9000, true, some(-400, 9000, 9));
      t.add("other_day", kDate, 100, 3000, false, some(100, 3000, 0));
      t.add("color", kColor, 0, 4, true, some(0, 4, 5));
      t.add("flag", kBool, 0, 1, true, some(0, 1, 3));
      t.add("weight", kDouble, 0, 0, true, some(-800, 800, 6));
      t.add("size", kDouble, 0, 0, false, some(-80, 80, 0));
      t.add("same", decimal(1), 7, 7, false, some(7, 7, 0));
      t.add("nothing", decimal(0), 5, 9, true, nullptr);
      const auto words = [&rng](unsigned nulls) {
        return [&rng, nulls](uint64_t) -> std::optional<std::string> {
          if (nulls && rng() % nulls == 0) return {};
          std::string s;
          for (uint64_t i = rng() % 4; i; --i) s += std::array{"ab", "b", "xyz", "special requests ", "a_c%"}[rng() % 5];
          return s;
        };
      };
      t.addText("note", true, words(5));
      t.addText("name", false, words(0));
    }
  }
  std::vector<TableData> data() const {
    std::vector<TableData> all;
    for (const auto& t : tables) all.push_back(t->data());
    return all;
  }
};

// ---- The meaning of a plan ------------------------------------------------------------------------

/// The number does not fit. The compiled plan may compute it or not, because it is free to leave out what nobody needs.
struct TooLarge {};
/// Joins on joins can have billions of rows, and here each takes a kilobyte.
struct TooManyRows {};

bool matchesNaively(std::string_view s, std::string_view pattern) {
  if (pattern.empty()) return s.empty();
  if (pattern[0] == '%') return matchesNaively(s, pattern.substr(1)) || (!s.empty() && matchesNaively(s.substr(1), pattern));
  return !s.empty() && (pattern[0] == '_' || pattern[0] == s[0]) && matchesNaively(s.substr(1), pattern.substr(1));
}

class Interpreter {
public:
  using Key = std::vector<std::pair<bool, Int>>; // whether it is null, and its number
  /// A row that the plan has put together. Columns that are computed once, such as aggregates, are in `values`.
  struct Row {
    Key key = {}; // of a group
    std::map<uint32_t, uint64_t> position;
    std::map<uint32_t, std::shared_ptr<const Row>> entry;
    std::map<uint32_t, Cell> values;
  };

  Interpreter(const Plan& plan, const TestData& data, std::span<const std::string> patterns, std::span<const ParameterValue> parameters)
      : plan_(plan), data_(data), patterns_(patterns), parameters_(parameters) {}

  std::vector<std::vector<Cell>> run() {
    for (const Expr& e : plan_.exprs) // generated code reads them before the first row, also if none comes
      if (const auto* scalar = std::get_if<Scalar>(&e)) evaluate(*scalar, {});
    const auto& output = std::get<Output>(plan_.nodes[plan_.output.index]);
    std::vector<std::vector<Cell>> rows;
    for (const Row& r : rowsOf(output.input)) {
      auto& row = rows.emplace_back();
      for (ColumnId c : std::span(plan_.columnLists).subspan(output.columns.first, output.columns.count)) row.push_back(valueOf(c, r));
    }
    return rows;
  }
  std::vector<Type> types() const {
    const auto& output = std::get<Output>(plan_.nodes[plan_.output.index]);
    std::vector<Type> all;
    for (ColumnId c : std::span(plan_.columnLists).subspan(output.columns.first, output.columns.count)) all.push_back(typeOf(c));
    return all;
  }

  Type typeOf(ExprId id) const {
    return std::visit(
        [&]<class E>(const E& e) -> Type {
          if constexpr (std::is_same_v<E, Constant> || std::is_same_v<E, Parameter>) return e.type;
          if constexpr (std::is_same_v<E, ColumnRef> || std::is_same_v<E, Scalar>) return typeOf(e.column);
          if constexpr (std::is_same_v<E, Binary>) {
            if (e.op >= BinaryOp::Less) return kBool;
            Type t = typeOf(e.a);
            if (e.op == BinaryOp::Mul && t.kind == Kind::Decimal) t.scale = static_cast<uint8_t>(t.scale + typeOf(e.b).scale);
            return t;
          }
          if constexpr (std::is_same_v<E, Unary>) {
            if (e.op == UnaryOp::Not || e.op == UnaryOp::IsNull) return kBool;
            if (e.op == UnaryOp::ToDouble) return kDouble;
            if (e.op == UnaryOp::Year || e.op == UnaryOp::Days) return decimal(0);
            if (e.op == UnaryOp::Floor || e.op == UnaryOp::Ceiling || e.op == UnaryOp::Round) return decimal(static_cast<uint8_t>(e.amount));
            return decimal(static_cast<uint8_t>(typeOf(e.a).scale + e.amount));
          }
          if constexpr (std::is_same_v<E, Case>) return typeOf(e.then);
          if constexpr (std::is_same_v<E, Mapped> || std::is_same_v<E, Translated>) return e.type;
          return kBool;
        },
        plan_.exprs[id.index]);
  }
  Type typeOf(ColumnId id) const {
    const Column& c = plan_.columns[id.index];
    if (const auto* t = std::get_if<TableColumn>(&c.value)) {
      const uint32_t table = std::get<Scan>(node(c.node)).table;
      Type type = data_.tables[table]->column(t->index).type;
      if (type.kind == Kind::Text) type.table = static_cast<uint16_t>(table), type.column = static_cast<uint16_t>(t->index);
      return type;
    }
    if (const auto* v = std::get_if<Computed>(&c.value)) return typeOf(v->value);
    if (const auto* k = std::get_if<FromEntry>(&c.value)) return typeOf(k->kept);
    if (const auto* k = std::get_if<GroupKey>(&c.value)) return typeOf(list(std::get<Aggregate>(node(c.node)).keys)[k->index]);
    if (std::holds_alternative<Found>(c.value)) return kBool;
    const auto& a = std::get<Aggregated>(c.value);
    if (a.function == Function::CountRows || a.function == Function::Count) return {.kind = Kind::Count};
    return a.function == Function::Average ? kDouble : typeOf(a.argument);
  }
  const std::string& text(const Type& type, uint64_t row) const { return data_.tables[type.table]->text(type.column, row); }

  /// Less, equal or greater, for values of one type that are not null.
  int order(const Type& type, const Cell& a, const Cell& b) const {
    if (type.kind == Kind::Double) return a.real < b.real ? -1 : a.real > b.real;
    if (type.kind == Kind::Text) return text(type, static_cast<uint64_t>(a.number)).compare(text(type, static_cast<uint64_t>(b.number)));
    return a.number < b.number ? -1 : a.number > b.number;
  }

private:
  const Node& node(NodeId id) const { return plan_.nodes[id.index]; }
  std::span<const ExprId> list(List<ExprId> l) const { return std::span(plan_.exprLists).subspan(l.first, l.count); }

  static Cell number(Int v) {
    if (v > INT64_MAX || v <= INT64_MIN) throw TooLarge();
    return {.null = false, .number = v};
  }
  static Cell real(double v) { return {.null = false, .real = v}; }
  static Cell whole(double v) {
    if (!(std::abs(v) < 0x1p63)) throw TooLarge();
    return number(static_cast<int64_t>(v));
  }
  /// Sums can have 128 bits, but keys and what tables keep can not.
  static Cell narrow(const Cell& c) { return c.null ? c : Cell{.null = false, .number = number(c.number).number, .real = c.real}; }

  Cell valueOf(ExprId id, const Row& row) {
    return std::visit([&](const auto& e) { return evaluate(e, row); }, plan_.exprs[id.index]);
  }
  Cell evaluate(const Constant& c, const Row&) {
    if (c.null) return {};
    return c.type.kind == Kind::Double ? real(std::bit_cast<double>(c.raw[0])) : number(static_cast<int64_t>(c.raw[0]));
  }
  Cell evaluate(const Parameter& p, const Row& row) {
    const auto [value, null] = parameters_[p.index];
    return evaluate(Constant{p.type, {static_cast<uint64_t>(value)}, null}, row);
  }
  Cell evaluate(const ColumnRef& r, const Row& row) { return narrow(valueOf(r.column, row)); }
  Cell evaluate(const Binary& b, const Row& row) {
    const Cell x = valueOf(b.a, row), y = valueOf(b.b, row);
    if (b.op == BinaryOp::And || b.op == BinaryOp::Or) {
      const Int decides = b.op == BinaryOp::Or;
      if ((!x.null && x.number == decides) || (!y.null && y.number == decides)) return number(decides);
      return x.null || y.null ? Cell{} : number(!decides);
    }
    if (x.null || y.null) return {};
    const Type type = typeOf(b.a);
    const bool isReal = type.kind == Kind::Double;
    const int o = b.op >= BinaryOp::Less ? order(type, x, y) : 0;
    switch (b.op) {
    case BinaryOp::Add: return isReal ? real(x.real + y.real) : number(x.number + y.number);
    case BinaryOp::Sub: return isReal ? real(x.real - y.real) : number(x.number - y.number);
    case BinaryOp::Mul: return isReal ? real(x.real * y.real) : number(x.number * y.number);
    case BinaryOp::Div: return y.real == 0 ? Cell{} : real(x.real / y.real);
    case BinaryOp::Less: return number(o < 0);
    case BinaryOp::LessEqual: return number(o <= 0);
    case BinaryOp::Equal: return number(o == 0);
    default: return number(o != 0);
    }
  }
  Cell evaluate(const Unary& u, const Row& row) {
    const Cell x = valueOf(u.a, row);
    if (u.op == UnaryOp::IsNull) return number(x.null);
    if (x.null) return {};
    switch (u.op) {
    case UnaryOp::Not: return number(!x.number);
    case UnaryOp::ToDouble: return real(static_cast<double>(x.number) / std::pow(10.0, typeOf(u.a).scale));
    case UnaryOp::Rescale: return number(x.number * static_cast<Int>(std::pow(10.0, u.amount)));
    case UnaryOp::Days: return number(x.number);
    case UnaryOp::Floor: return whole(std::floor(x.real));
    case UnaryOp::Ceiling: return whole(std::ceil(x.real));
    case UnaryOp::Round: return whole(std::round(x.real * std::pow(10.0, u.amount)));
    default: {
      using namespace std::chrono;
      return number(static_cast<int>(year_month_day(sys_days(std::chrono::year(1992) / 1 / 1) + days(static_cast<int>(x.number))).year()));
    }
    }
  }
  Cell evaluate(const Case& c, const Row& row) {
    const Cell condition = valueOf(c.condition, row), then = valueOf(c.then, row), otherwise = valueOf(c.otherwise, row);
    return !condition.null && condition.number ? then : otherwise;
  }
  Cell evaluate(const Mapped& m, const Row& row) {
    const Cell x = valueOf(m.value, row);
    const Int i = x.number - m.first;
    if (x.null || i < 0 || i >= Int{m.bytes.count}) return {};
    return number(plan_.bytes[m.bytes.first + static_cast<size_t>(i)]);
  }
  Cell evaluate(const Translated& t, const Row& row) {
    const Cell x = valueOf(t.value, row);
    return x.null ? Cell{} : number(Int{t.by->base} + t.by->numbers[static_cast<size_t>(x.number - t.by->first + 1)]);
  }
  Cell evaluate(const TextTest& t, const Row& row) {
    const Cell x = valueOf(t.column, row);
    if (x.null) return {};
    const std::string& s = text(typeOf(t.column), static_cast<uint64_t>(x.number));
    const std::string& p = patterns_[t.pattern];
    switch (plan_.patterns[t.pattern].test) {
    case TextFilter::Test::Like: return number(matchesNaively(s, p));
    case TextFilter::Test::Less: return number(s < p);
    default: return number(s <= p);
    }
  }
  Cell evaluate(const Scalar& s, const Row&) {
    if (const auto known = scalars_.find(s.column.index); known != scalars_.end()) return known->second;
    const auto rows = rowsOf(plan_.columns[s.column.index].node);
    return scalars_[s.column.index] = rows.empty() ? Cell{} : narrow(valueOf(s.column, rows[0]));
  }

  Cell valueOf(ColumnId id, const Row& row) {
    if (const auto known = row.values.find(id.index); known != row.values.end()) return known->second;
    const Column& c = plan_.columns[id.index];
    if (const auto* t = std::get_if<TableColumn>(&c.value)) return data_.tables[std::get<Scan>(node(c.node)).table]->cell(t->index, row.position.at(c.node.index));
    if (const auto* v = std::get_if<Computed>(&c.value)) return valueOf(v->value, row);
    const auto& entry = row.entry.at(c.node.index);
    if (std::holds_alternative<Found>(c.value)) return number(entry != nullptr);
    return entry ? valueOf(std::get<FromEntry>(c.value).kept, *entry) : Cell{};
  }

  Key keyOf(List<ExprId> keys, const Row& row) {
    Key key;
    for (ExprId e : list(keys)) {
      const Cell v = narrow(valueOf(e, row));
      key.emplace_back(v.null, v.number);
    }
    return key;
  }
  static bool hasNull(const Key& key) { return std::ranges::any_of(key, &std::pair<bool, Int>::first); }

  std::multimap<Key, std::shared_ptr<const Row>> tableOf(NodeId id) {
    std::multimap<Key, std::shared_ptr<const Row>> table;
    if (std::holds_alternative<Aggregate>(node(id)) || std::holds_alternative<GroupJoin>(node(id))) {
      for (const Row& r : rowsOf(id))
        if (!hasNull(r.key)) table.emplace(r.key, std::make_shared<Row>(r));
      return table;
    }
    const auto& build = std::get<HashBuild>(node(id));
    for (const Row& r : rowsOf(build.input)) {
      const Key key = keyOf(build.keys, r);
      if (hasNull(key) || (build.duplicates == Duplicates::Drop && table.contains(key))) continue;
      check(build.duplicates != Duplicates::Refuse || !table.contains(key), "the keys of random plans are unique if they have to");
      for (const Column& c : plan_.columns) // entries keep values that nobody may look at, so that is where they have to fit
        if (const auto* kept = std::get_if<FromEntry>(&c.value)) {
          const auto* probe = std::get_if<HashProbe>(&node(c.node));
          const auto* join = std::get_if<GroupJoin>(&node(c.node));
          if ((probe && probe->build == id) || (join && join->build == id)) narrow(valueOf(kept->kept, r));
        }
      table.emplace(key, std::make_shared<Row>(r));
    }
    return table;
  }

  /// For every column of the node that the plan has.
  template <class F>
  void fill(NodeId id, Row& row, F&& value) {
    for (uint32_t c = 0; c < plan_.columns.size(); ++c)
      if (plan_.columns[c].node == id) row.values[c] = value(plan_.columns[c]);
  }

  std::vector<Row> rowsOf(NodeId id) {
    if (const auto known = finished_.find(id.index); known != finished_.end()) return known->second;
    std::vector<Row> rows;
    const Node& n = node(id);
    if (const auto* scan = std::get_if<Scan>(&n)) {
      for (uint64_t i = 0; i < data_.tables[scan->table]->rows(); ++i) rows.push_back({.position = {{id.index, i}}});
    } else if (const auto* project = std::get_if<Project>(&n)) {
      rows = rowsOf(project->input);
    } else if (const auto* filter = std::get_if<Filter>(&n)) {
      for (Row& r : rowsOf(filter->input))
        if (std::ranges::count_if(list(filter->predicates), [&](ExprId p) { const Cell c = valueOf(p, r); return !c.null && c.number; }) == filter->predicates.count) // all are computed
          rows.push_back(std::move(r));
    } else if (const auto* probe = std::get_if<HashProbe>(&n)) {
      const auto table = tableOf(probe->build);
      for (Row& r : rowsOf(probe->input)) {
        const Key key = keyOf(probe->keys, r);
        const auto [first, last] = hasNull(key) ? std::pair(table.end(), table.end()) : table.equal_range(key);
        const bool found = first != last;
        const auto pass = [&](std::shared_ptr<const Row> e) {
          if (rows.size() == 200'000) throw TooManyRows();
          rows.push_back(r), rows.back().entry[id.index] = std::move(e);
        };
        switch (probe->join) {
        case Join::Inner:
        case Join::Outer:
          for (auto e = first; e != last; ++e) pass(e->second);
          if (!found && probe->join == Join::Outer) pass(nullptr);
          break;
        case Join::Semi: if (found) pass(first->second); break;
        case Join::Anti: if (!found) pass(nullptr); break;
        case Join::Mark: pass(found ? first->second : nullptr);
        }
      }
    } else if (const auto* collect = std::get_if<Collect>(&n)) {
      for (const Row& r : rowsOf(collect->input)) fill(id, rows.emplace_back(), [&](const Column& c) { return valueOf(std::get<Computed>(c.value).value, r); });
    } else if (const auto* top = std::get_if<TopK>(&n)) {
      rows = rowsOf(top->input);
      const auto keys = std::span(plan_.sortKeys).subspan(top->order.first, top->order.count);
      std::vector<Cell> cells; // of all rows, so that comparisons compute nothing
      for (const Row& r : rows)
        for (const SortKey& k : keys) cells.push_back(valueOf(k.column, r));
      std::vector<Type> types;
      for (const SortKey& k : keys) types.push_back(typeOf(k.column));
      std::vector<size_t> sorted(rows.size());
      std::iota(sorted.begin(), sorted.end(), size_t{0});
      std::ranges::stable_sort(sorted, [&](size_t a, size_t b) {
        for (size_t k = 0; k < keys.size(); ++k) {
          const Cell &x = cells[a * keys.size() + k], &y = cells[b * keys.size() + k];
          if (x.null != y.null) return x.null == keys[k].nullsFirst;
          if (x.null) continue;
          if (const int o = order(types[k], x, y)) return (o < 0) != keys[k].descending;
        }
        return false;
      });
      std::vector<Row> wanted;
      for (size_t n = top->skip; n < sorted.size() && wanted.size() < top->limit; ++n) wanted.push_back(std::move(rows[sorted[n]]));
      rows = std::move(wanted);
    } else {
      aggregate(id, rows);
    }
    const bool once = std::holds_alternative<Collect>(n) || std::holds_alternative<Aggregate>(n) || std::holds_alternative<GroupJoin>(n);
    return once ? finished_[id.index] = rows : rows;
  }

  void aggregate(NodeId id, std::vector<Row>& rows) {
    std::map<Key, std::pair<std::shared_ptr<const Row>, std::vector<Row>>> groups;
    const auto* join = std::get_if<GroupJoin>(&node(id));
    if (join) {
      const auto table = tableOf(join->build);
      for (Row& r : rowsOf(join->input)) {
        const Key key = keyOf(join->keys, r);
        const auto e = hasNull(key) ? table.end() : table.find(key);
        if (e == table.end()) continue;
        r.entry[id.index] = e->second;
        auto& [entry, members] = groups[key];
        entry = e->second;
        members.push_back(std::move(r));
      }
    } else {
      const auto& a = std::get<Aggregate>(node(id));
      if (!a.keys.count) groups[{}];
      for (Row& r : rowsOf(a.input)) groups[keyOf(a.keys, r)].second.push_back(std::move(r));
    }
    for (auto& [key, group] : groups) {
      auto& [entry, members] = group;
      rows.emplace_back().key = key;
      fill(id, rows.back(), [&](const Column& c) -> Cell {
        if (const auto* k = std::get_if<GroupKey>(&c.value)) return {key[k->index].first, key[k->index].second};
        if (const auto* kept = std::get_if<FromEntry>(&c.value)) return valueOf(kept->kept, *entry);
        return aggregated(std::get<Aggregated>(c.value), members);
      });
    }
  }
  Cell aggregated(const Aggregated& a, const std::vector<Row>& members) {
    if (a.function == Function::CountRows) return number(Int{members.size()});
    const Type type = typeOf(a.argument);
    Cell result;
    Int sum = 0, count = 0;
    double real = 0;
    for (const Row& r : members) {
      const Cell v = valueOf(a.argument, r);
      if (v.null) continue;
      sum += v.number, real += v.real, ++count;
      if (result.null || (a.function == Function::Min && order(type, v, result) < 0) || (a.function == Function::Max && order(type, v, result) > 0)) result = v;
    }
    if (a.function == Function::Count) return number(count);
    if (!count) return {};
    const bool isReal = type.kind == Kind::Double;
    if (a.function == Function::Sum) return isReal ? Interpreter::real(real) : Cell{.null = false, .number = sum};
    if (a.function == Function::Average) return Interpreter::real((isReal ? real : static_cast<double>(sum)) / static_cast<double>(count) / std::pow(10.0, type.scale));
    return result;
  }

  const Plan& plan_;
  const TestData& data_;
  const std::span<const std::string> patterns_;
  const std::span<const ParameterValue> parameters_;
  std::map<uint32_t, std::vector<Row>> finished_;
  std::map<uint32_t, Cell> scalars_; // by column
};

// ---- Random plans ---------------------------------------------------------------------------------

/// Plans with these seeds and larger ones also have translations. The others are as they were before there were any.
constexpr uint64_t kNewer = 1'000'000'000;

/// Everything that plan.h has can occur. There is no regard for whether it is of any use.
class RandomPlan {
public:
  /// With `parameters`, there is one in place of every other constant.
  RandomPlan(Plan& plan, const TestData& data, uint64_t seed, bool parameters) : plan_(plan), b_(plan), data_(data), rng_(seed), parametersRng_(seed + 1), withParameters_(parameters), translates_(seed >= kNewer) {}

  /// Returns whether the order of the result is defined.
  bool make() {
    for (uint64_t n = pick(3); n; --n) scalars_.push_back(scalar());
    Stream s = chance(8) ? groupJoin() : scan(0);
    for (uint64_t n = pick(3); n; --n) join(s);
    if (chance(3)) filter(s);
    if (chance(4)) collect(s);
    if (chance(5)) join(s);
    if (chance(5)) return finish(s);
    aggregate(s);
    if (chance(3)) { // HAVING, and a second aggregation of its result
      filter(s);
      if (chance(2)) join(s);
      if (chance(2)) aggregate(s);
      else collect(s);
    }
    return finish(s);
  }
  const std::vector<std::string>& patterns() const { return patterns_; }
  const std::vector<ParameterValue>& parameters() const { return parameters_; }

private:
  struct Term {
    Value value;
    Type type;
    std::optional<ColumnId> text = {}; // of the scan, so that it can be tested
    bool exact = true;                 // no sum of doubles, which depends on the order
    bool unique = false;               // as long as no join multiplies the rows
    bool positive = false;             // or zero, and never null
  };
  /// Rows and what is known about them.
  struct Stream {
    NodeId node;
    std::vector<Term> terms;
    bool multiplied = false; // a join has done that, so they have to be collected before they can be in a table
    bool ends = false;       // `node` ends a pipeline
    std::vector<ColumnId> columns = {}; // then these are its columns
  };
  uint64_t pick(uint64_t n) { return rng_() % n; }
  bool chance(uint64_t n) { return pick(n) == 0; }
  int64_t between(int64_t lo, int64_t hi) { return lo + static_cast<int64_t>(pick(static_cast<uint64_t>(hi - lo + 1))); }

  Value constant(Type type, int64_t v, bool null = false) {
    if (withParameters_ && parametersRng_() % 2) {
      Parameter p{.index = static_cast<uint32_t>(parameters_.size()), .type = type, .lo = 0, .hi = type.kind == Kind::Bool ? 1 : 4, .nullable = null || parametersRng_() % 2};
      const auto distance = [&] { return static_cast<int64_t>(parametersRng_() % std::array{1, 100, 5000}[parametersRng_() % 3]); };
      if (type.kind == Kind::Decimal || type.kind == Kind::Date) p.lo = v - distance(), p.hi = v + distance();
      if (type.kind == Kind::Decimal && parametersRng_() % 5 == 0) p.lo = INT64_MIN, p.hi = INT64_MAX;
      if (type.kind == Kind::Double) p.lo = INT64_MIN, p.hi = INT64_MAX;
      parameters_.push_back({type.kind == Kind::Double ? std::bit_cast<int64_t>(static_cast<double>(v) / 8) : v, null});
      return b_.parameter(p);
    }
    return {&plan_, plan_.add(Expr(Constant{type, {type.kind == Kind::Double ? std::bit_cast<uint64_t>(static_cast<double>(v) / 8) : static_cast<uint64_t>(v)}, null}))};
  }

  Stream scan(uint32_t table) {
    const NodeId node = plan_.add(Scan{table});
    Stream s{node, {}};
    const TestTable& t = *data_.tables[table];
    for (uint32_t c = 0; c < t.columns(); ++c) {
      if (!*t.column(c).name) continue;
      const ColumnId id = plan_.add(Column{node, TableColumn{c}});
      const ColumnSchema& schema = t.column(c);
      Term term{b_.value(id), schema.type};
      term.unique = schema.unique, term.positive = schema.type == decimal(2) && !schema.nullable && schema.base >= 0;
      if (term.type.kind == Kind::Text) term.text = id, term.type.table = static_cast<uint16_t>(table), term.type.column = static_cast<uint16_t>(c);
      s.terms.push_back(term);
    }
    if (chance(2)) filter(s);
    if (chance(4)) { // some new columns
      s.node = b_.project(s.node);
      std::vector<Term> added; // they do not see each other
      for (uint64_t n = 1 + pick(3); n; --n) {
        const Type type = std::array{decimal(2), kBool, kDouble, kDate}[pick(4)];
        added.push_back({b_.value(b_.computed(s.node, value(s, type, 2))), type});
      }
      s.terms.insert(s.terms.end(), added.begin(), added.end());
    }
    return s;
  }

  /// A column of this type, if there is one.
  std::optional<Value> column(const Stream& s, const Type& type) {
    std::vector<Value> fitting;
    for (const Term& t : s.terms)
      if (t.type == type && t.exact) fitting.push_back(t.value);
    for (const auto& [v, t] : scalars_)
      if (t == type && chance(3)) fitting.push_back(v);
    if (fitting.empty()) return {};
    return fitting[pick(fitting.size())];
  }

  Value leaf(const Stream& s, const Type& type) {
    if (!chance(4))
      if (const auto c = column(s, type)) return *c;
    if (chance(12)) return constant(type, 0, true);
    switch (type.kind) {
    case Kind::Bool: return constant(type, between(0, 1));
    case Kind::Date: return constant(type, between(-500, 9000));
    case Kind::Enum: return constant(type, between(0, 4));
    case Kind::Double: return constant(type, between(-400, 400));
    default: return constant(type, chance(3) ? between(-2, 2) : between(-3000, 30'000));
    }
  }

  Value value(const Stream& s, const Type& type, int depth) {
    if (depth == 0 || chance(4)) return leaf(s, type);
    if (type.kind == Kind::Bool) return condition(s, depth);
    if (chance(5)) return condition(s, depth - 1).choose(value(s, type, depth - 1), chance(3) ? constant(type, 0, chance(2)) : value(s, type, depth - 1));
    if (type.kind == Kind::Double) {
      if (chance(3)) return value(s, decimal(std::array<uint8_t, 3>{0, 2, 4}[pick(3)]), depth - 1).toDouble();
      const Value x = value(s, type, depth - 1), y = value(s, type, depth - 1);
      return chance(4) ? x + y : chance(3) ? x - y : chance(2) ? x * y : x / y;
    }
    if (type.kind == Kind::Decimal) {
      if (type.scale == 0 && chance(4)) return value(s, kDate, depth - 1 > 0 ? 1 : 0).year();
      if (translates_ && chance(5)) {
        if (type.scale == 0 && chance(2)) return value(s, kDate, depth - 1 > 0 ? 1 : 0).days();
        const Value x = value(s, kDouble, depth - 1);
        return type.scale ? x.round(type.scale) : chance(3) ? x.round(0) : chance(2) ? x.floor() : x.ceiling();
      }
      if (type.scale == 2 && chance(6)) return mapped(s, type);
      if (translates_ && chance(8)) return translated(s, type);
      if (type.scale >= 2 && chance(6)) return value(s, decimal(type.scale - 2), depth - 1).rescale(2);
      if (chance(2)) {
        const Value x = value(s, type, depth - 1), y = value(s, type, depth - 1);
        return chance(2) ? x + y : x - y;
      }
      const auto scale = static_cast<uint8_t>(type.scale >= 2 && chance(2) ? 2 : 0);
      return value(s, decimal(type.scale - scale), depth - 1) * leaf(s, decimal(scale));
    }
    if (translates_ && type == kColor && chance(3)) return translated(s, type);
    return leaf(s, type);
  }

  /// A lookup of a column with few values.
  Value mapped(const Stream& s, const Type& type) {
    std::vector<Term> small;
    for (const Term& t : s.terms)
      if (t.type == kColor) small.push_back(t);
    const Value from = small.empty() ? constant(kColor, 2) : small[pick(small.size())].value;
    std::vector<uint8_t> bytes;
    for (uint64_t n = 2 + pick(6); n; --n) bytes.push_back(static_cast<uint8_t>(type == kBool ? pick(2) : pick(200)));
    return {&plan_, plan_.add(Expr(Mapped{from.id(), between(-1, 1), plan_.list(bytes), type}))};
  }

  /// The same with larger numbers.
  Value translated(const Stream& s, const Type& type) {
    std::vector<Term> small;
    for (const Term& t : s.terms)
      if (t.type == kColor) small.push_back(t);
    const Value from = small.empty() ? constant(kColor, 2) : small[pick(small.size())].value;
    Translation by{.first = between(-2, 0), .largest = type == kColor ? 4 : chance(3) ? 9 : chance(2) ? 70'000 : UINT32_MAX >> 12, .base = type == kColor ? 0 : between(-2000, 2000)};
    auto& numbers = numbers_.emplace_back(static_cast<size_t>(6 - by.first) + pick(3));
    for (uint32_t& n : numbers) n = static_cast<uint32_t>(pick(uint64_t{by.largest} + 1));
    by.numbers = numbers;
    return {&plan_, plan_.add(Expr(Translated{from.id(), &translations_.emplace_back(by), type}))};
  }

  Value condition(const Stream& s, int depth) {
    if (depth > 0 && chance(2)) {
      const Value x = condition(s, depth - 1);
      if (chance(4)) return !x;
      if (chance(8)) return x.isNull();
      const Value y = condition(s, depth - 1);
      return chance(2) ? x && y : x || y;
    }
    if (chance(8)) return leaf(s, kBool);
    if (chance(8)) return mapped(s, kBool);
    if (chance(4)) {
      std::vector<ColumnId> texts;
      for (const Term& t : s.terms)
        if (t.text) texts.push_back(*t.text);
      if (!texts.empty()) {
        static constexpr std::array kPatterns{"%ab%", "b%", "%special%requests%", "_b%", "%\x5f", "xyz", "%", "", "a_c%", "%b"};
        const auto test = std::array{TextFilter::Test::Like, TextFilter::Test::Like, TextFilter::Test::Less, TextFilter::Test::LessEqual}[pick(4)];
        const std::string text = kPatterns[pick(kPatterns.size())];
        patterns_.push_back(text);
        const uint32_t pattern = plan_.add(TextPattern{test, test == TextFilter::Test::Like ? LikePattern(text) : LikePattern::exactly(text)});
        return {&plan_, plan_.add(Expr(TextTest{texts[pick(texts.size())], pattern}))};
      }
    }
    const Type type = std::array{decimal(0), decimal(2), decimal(2), decimal(4), kDate, kColor, kDouble}[pick(7)];
    const Value x = value(s, type, depth > 0 ? 1 : 0), y = leaf(s, type);
    if (chance(8)) return x.isNull();
    const auto op = std::array{BinaryOp::Less, BinaryOp::LessEqual, BinaryOp::Equal, BinaryOp::NotEqual}[pick(4)];
    return chance(2) ? Value{&plan_, plan_.add(Expr(Binary{op, x.id(), y.id()}))} : Value{&plan_, plan_.add(Expr(Binary{op, y.id(), x.id()}))};
  }

  void filter(Stream& s) {
    std::vector<Value> predicates;
    for (uint64_t n = pick(3); n; --n) predicates.push_back(condition(s, static_cast<int>(pick(3))));
    if (chance(20)) predicates.push_back(constant(kBool, 0, chance(2))); // nothing gets any further
    s.node = b_.filter(s.node, predicates);
    s.ends = false;
  }

  void collect(Stream& s) {
    const NodeId rows = b_.collect(s.node);
    Stream all{rows, {}, false, true};
    for (uint64_t n = 2 + pick(6); n; --n) {
      const Term& t = s.terms[pick(s.terms.size())];
      const ColumnId c = b_.computed(rows, t.value);
      if (std::ranges::find(all.columns, c) != all.columns.end()) continue;
      all.terms.push_back({b_.value(c), t.type, {}, t.exact, t.unique && !s.multiplied}), all.columns.push_back(c);
    }
    const ColumnId c = b_.computed(rows, value(s, decimal(2), 2));
    all.terms.push_back({b_.value(c), decimal(2)}), all.columns.push_back(c);
    s = all;
    if (chance(3)) s.node = order(s, chance(2)), s.ends = false;
  }

  /// Rows that are equal in all columns can come in any order.
  NodeId order(const Stream& s, bool limited) {
    std::vector<SortKey> keys;
    for (ColumnId c : s.columns) keys.push_back({c, chance(2), chance(2)});
    std::ranges::shuffle(keys, rng_);
    return plan_.add(TopK{s.node, plan_.list(keys), limited ? pick(50) : TopK::kAll, chance(3) ? pick(20) : 0});
  }

  void join(Stream& s) {
    Stream build = scan(1 + static_cast<uint32_t>(pick(2)));
    if (chance(4)) join(build);
    if (chance(6)) aggregate(build);
    const auto kind = std::array{Join::Inner, Join::Inner, Join::Semi, Join::Anti, Join::Outer, Join::Mark}[pick(6)];
    if (chance(3)) return joinDirect(s, build, kind);
    if (build.multiplied) collect(build);
    std::vector<Value> mine, theirs;
    for (uint64_t n = chance(3) ? 2 : 1; n; --n) {
      const Type type = chance(4) ? kColor : decimal(0);
      const auto x = column(s, type), y = column(build, type);
      mine.push_back(x ? *x : constant(type, 1)), theirs.push_back(y ? *y : constant(type, 1));
    }
    const bool any = kind != Join::Inner && kind != Join::Outer;
    const NodeId table = b_.hashBuild(build.node, theirs, any && chance(2) ? Duplicates::Drop : Duplicates::Keep);
    s.node = b_.hashProbe(s.node, table, mine, kind);
    s.ends = false;
    s.multiplied |= !any;
    if (kind == Join::Mark) s.terms.push_back({b_.value(b_.found(s.node)), kBool});
    if (any) return;
    for (uint64_t n = 1 + pick(5); n; --n) {
      const Term& t = build.terms[pick(build.terms.size())];
      s.terms.push_back({b_.value(b_.fromEntry(s.node, b_.computed(table, t.value))), t.type, {}, t.exact});
    }
  }

  /// A lookup in a direct table: of groups, of rows with a unique key, or of whether there are any rows.
  void joinDirect(Stream& s, Stream& build, Join kind) {
    const bool any = kind != Join::Inner && kind != Join::Outer;
    std::vector<Term> mine, theirs;
    const auto match = [&](Type type, std::optional<Value> y) {
      const auto x = column(s, type);
      mine.push_back({x ? *x : constant(type, 1), type}), theirs.push_back({y ? *y : constant(type, 1), type});
    };
    const auto valuesOf = [](const std::vector<Term>& terms) {
      std::vector<Value> values;
      for (const Term& t : terms) values.push_back(t.value);
      return values;
    };
    const auto unique = std::ranges::find_if(build.terms, &Term::unique);
    NodeId table;
    if (chance(4)) {
      build = groupJoin();
      table = build.node;
      mine.push_back({column(s, decimal(0)).value_or(constant(decimal(0), 1)), decimal(0)});
    } else if (unique != build.terms.end() && !build.multiplied && chance(2)) {
      match(unique->type, unique->value);
      if (chance(4)) match(kColor, column(build, kColor));
      if (chance(3)) std::ranges::reverse(mine), std::ranges::reverse(theirs);
      table = b_.hashBuild(build.node, valuesOf(theirs), Duplicates::Refuse, Placement::Direct);
    } else {
      for (uint64_t n = 1 + pick(2); n; --n) {
        const Type type = chance(3) ? kColor : chance(6) ? kBool : decimal(0);
        match(type, column(build, type));
      }
      if (any && chance(2)) {
        table = b_.hashBuild(build.node, valuesOf(theirs), Duplicates::Drop, Placement::Direct);
        if (translates_) std::get<HashBuild>(plan_.nodes[table.index]).readFirst = chance(2);
      } else {
        aggregate(build, theirs, chance(3) ? Grouping::Local : Grouping::Shared);
        table = build.node;
      }
    }
    s.node = b_.hashProbe(s.node, table, valuesOf(mine), kind);
    s.ends = false;
    if (kind == Join::Mark) s.terms.push_back({b_.value(b_.found(s.node)), kBool});
    if (any) return;
    for (uint64_t n = 1 + pick(5); n; --n) {
      const size_t i = pick(build.terms.size());
      const Term& t = build.terms[i];
      const ColumnId kept = build.ends && build.node == table ? build.columns[i] : b_.computed(table, t.value);
      s.terms.push_back({b_.value(b_.fromEntry(s.node, kept)), t.type, {}, t.exact});
    }
  }

  /// Rows of one table, grouped by the unique key of another one.
  Stream groupJoin() {
    Stream build = scan(1 + static_cast<uint32_t>(pick(2))), s = scan(static_cast<uint32_t>(pick(2)));
    if (chance(3)) join(s);
    const Placement placement = chance(2) ? Placement::Direct : Placement::Hashed;
    const Value key = std::ranges::find_if(build.terms, &Term::unique)->value;
    const NodeId table = b_.hashBuild(build.node, key, chance(2) && placement == Placement::Hashed ? Duplicates::Drop : Duplicates::Refuse, placement);
    const Value mine = *column(s, decimal(0));
    if (chance(3)) { // looks for the entries before, with the same key most often
      s.node = b_.hashProbe(s.node, table, chance(4) ? *column(s, decimal(0)) : mine, chance(2) ? Join::Semi : Join::Inner);
      s.ends = false;
      if (chance(2)) join(s);
      if (chance(2)) filter(s);
    }
    const NodeId groups = b_.groupJoin(s.node, table, mine);
    if (translates_ && placement == Placement::Direct && chance(2)) std::get<GroupJoin>(plan_.nodes[groups.index]).own = true;
    if (translates_) std::get<GroupJoin>(plan_.nodes[groups.index]).readFirst = chance(2);
    Stream all{groups, {}, false, true};
    for (uint64_t n = 1 + pick(4); n; --n) {
      const size_t i = chance(3) ? 0 : pick(build.terms.size()); // most often the key
      const Term& t = build.terms[i];
      const ColumnId c = b_.fromEntry(groups, b_.computed(table, t.value));
      if (std::ranges::find(all.columns, c) != all.columns.end()) continue;
      all.terms.push_back({b_.value(c), t.type, {}, t.exact, t.unique}), all.columns.push_back(c);
      if (chance(3)) s.terms.push_back({b_.value(c), t.type, {}, t.exact}); // can be aggregated, too
    }
    addAggregates(s, all, Grouping::Shared);
    return all;
  }

  void aggregate(Stream& s) {
    const Grouping grouping = std::array{Grouping::Hash, Grouping::Partitioned, Grouping::Shared, Grouping::Local, Grouping::Array}[pick(5)];
    const bool few = grouping != Grouping::Hash && grouping != Grouping::Partitioned; // there are not too many possible keys
    std::vector<Term> keys;
    for (uint64_t n = pick(few ? 3 : 4); n; --n) {
      const Type type = few ? std::array{decimal(0), kColor, kBool}[pick(3)] : std::array{decimal(0), decimal(0), decimal(2), kColor, kDate, kBool}[pick(6)];
      const auto counted = column(s, {.kind = Kind::Count});
      if (counted && chance(3)) keys.push_back({*counted, {.kind = Kind::Count}});
      else if (few) keys.push_back({leaf(s, type), type});
      else keys.push_back({chance(3) ? value(s, type, 1) : leaf(s, type), type});
    }
    aggregate(s, keys, keys.empty() ? Grouping::Hash : grouping);
  }
  /// A number that is never negative.
  Value positive(const Stream& s) {
    for (const Term& t : s.terms)
      if (t.positive && chance(2)) return t.value;
    const int64_t then = between(0, 5), otherwise = between(0, 3);
    return condition(s, 1).choose(b_.constant(Dec<2>{static_cast<uint64_t>(then)}), b_.constant(Dec<2>{static_cast<uint64_t>(otherwise)}));
  }
  void aggregate(Stream& s, std::span<const Term> keys, Grouping grouping) {
    std::vector<Value> values;
    for (const Term& k : keys) values.push_back(k.value);
    const NodeId groups = b_.aggregate(s.node, values, grouping);
    if (translates_) std::get<Aggregate>(plan_.nodes[groups.index]).readFirst = chance(2);
    Stream all{groups, {}, false, true};
    for (uint32_t i = 0; i < keys.size(); ++i) add(all, b_.groupKey(groups, i), keys[i].type, true);
    addAggregates(s, all, grouping, keys);
    s = all;
  }
  void add(Stream& all, ColumnId c, Type type, bool exact) {
    if (std::ranges::find(all.columns, c) != all.columns.end()) return;
    all.terms.push_back({b_.value(c), type, {}, exact}), all.columns.push_back(c);
  }
  void addAggregates(const Stream& s, Stream& all, Grouping grouping, std::span<const Term> keys = {}) {
    const NodeId groups = all.node;
    const auto add = [&](ColumnId c, Type type, bool exact) { this->add(all, c, type, exact); };
    if (grouping == Grouping::Local) {
      for (uint64_t n = 1 + pick(3); n; --n) {
        if (chance(3)) add(b_.countRows(groups), {.kind = Kind::Count}, true);
        else if (chance(3)) add(b_.aggregated(groups, Function::Count, value(s, kDouble, 1)), {.kind = Kind::Count}, true);
        else add(b_.sum(groups, positive(s)), decimal(2), true);
      }
      return;
    }
    for (uint64_t n = 1 + pick(6); n; --n) {
      switch (pick(8)) {
      case 0: add(b_.countRows(groups), {.kind = Kind::Count}, true); break;
      case 1: {
        const Type type = std::array{decimal(2), kBool, kDouble}[pick(3)];
        add(b_.aggregated(groups, Function::Count, value(s, type, 2)), {.kind = Kind::Count}, true);
        break;
      }
      case 2: {
        const Type type = std::array{decimal(0), decimal(2), kDate, kColor}[pick(4)];
        add(b_.aggregated(groups, chance(2) ? Function::Min : Function::Max, value(s, type, 1)), type, true);
        break;
      }
      case 3: if (!keys.empty()) {
        const Term& k = keys[pick(keys.size())];
        if (grouping != Grouping::Array || k.type != kBool) add(b_.aggregated(groups, Function::Any, k.value), k.type, true);
        break;
      } [[fallthrough]];
      case 4:
        if (grouping == Grouping::Shared) add(b_.sum(groups, positive(s)), decimal(2), true);
        else add(b_.sum(groups, value(s, kDouble, 1)), kDouble, false);
        break;
      case 5: add(b_.average(groups, value(s, chance(3) && grouping != Grouping::Shared ? kDouble : decimal(2), 1)), kDouble, false); break;
      default: {
        const Type type = decimal(std::array<uint8_t, 3>{0, 2, 4}[pick(3)]);
        add(b_.sum(groups, value(s, type, 2)), type, true);
      }
      }
    }
  }

  /// A value from a query with a single row.
  std::pair<Value, Type> scalar() {
    Stream s = scan(2);
    if (chance(4)) { // perhaps no row at all
      const NodeId rows = b_.collect(b_.filter(s.node, {s.terms[0].value.with(BinaryOp::Equal, constant(decimal(0), between(0, 6)))}));
      const Term& t = s.terms[pick(s.terms.size() - 2)]; // no text
      return {scalarOf(b_.computed(rows, t.value)), t.type};
    }
    aggregate(s, {}, Grouping::Hash);
    const size_t i = pick(s.terms.size());
    if (!s.terms[i].exact) return {constant(decimal(0), 3), decimal(0)};
    return {scalarOf(s.columns[i]), s.terms[i].type};
  }
  Value scalarOf(ColumnId c) { return {&plan_, plan_.add(Expr(Scalar{c}))}; }

  bool finish(Stream& s) {
    if (!s.ends) collect(s);
    if (!s.ends) { // it has been put in order already
      b_.output(s.node, s.columns);
      return std::ranges::all_of(s.terms, &Term::exact);
    }
    const bool exact = std::ranges::all_of(s.terms, &Term::exact), ordered = exact && chance(2);
    b_.output(ordered ? order(s, chance(2)) : s.node, s.columns);
    return ordered;
  }

  Plan& plan_;
  Builder b_;
  const TestData& data_;
  std::mt19937_64 rng_, parametersRng_;
  const bool withParameters_;
  const bool translates_;
  std::vector<ParameterValue> parameters_;
  std::vector<std::pair<Value, Type>> scalars_;
  std::vector<std::string> patterns_;
  std::deque<Translation> translations_; // the plan refers to these
  std::deque<std::vector<uint32_t>> numbers_;
};

// ---- Comparison -----------------------------------------------------------------------------------

std::string toString(const std::vector<Cell>& row) {
  std::string s;
  for (const Cell& c : row) s += c.null ? " null" : c.real != 0 ? std::format(" {}", c.real) : std::format(" {}", c.number);
  return s;
}

/// Sums of doubles depend on the order, so they only have to be close.
bool isClose(const Type& type, const Cell& a, const Cell& b) {
  if (a.null != b.null) return false;
  if (a.null) return true;
  if (type.kind != Kind::Double) return a.number == b.number;
  return a.real == b.real || std::abs(a.real - b.real) <= 1e-9 * std::max({std::abs(a.real), std::abs(b.real), 1.0}) || (std::isnan(a.real) && std::isnan(b.real));
}

/// The first row that has this text.
Int rowOf(const TestData& data, const Type& type, std::string_view text) { return data.tables[type.table]->find(type.column, text); }

using Table = std::vector<std::vector<Cell>>;

/// Whether `a` comes before `b` in an order that does not depend on the last digits of doubles, if it can be avoided.
bool comesBefore(std::span<const Type> types, const std::vector<Cell>& a, const std::vector<Cell>& b) {
  for (const bool real : {false, true}) // what is exact comes first
    for (size_t i = 0; i < types.size(); ++i) {
      if ((types[i].kind == Kind::Double) != real) continue;
      if (a[i].null != b[i].null) return a[i].null;
      if (!a[i].null && !isClose(types[i], a[i], b[i])) return real ? a[i].real < b[i].real : a[i].number < b[i].number;
    }
  return false;
}

Table tableOf(const Result& result, const TestData& data, std::span<const Type> types) {
  Table table;
  for (const Batch& b : result.batches)
    for (uint64_t r = 0; r < b.rows(); ++r) {
      auto& row = table.emplace_back();
      for (size_t c = 0; c < types.size(); ++c) {
        Cell cell{.null = b.isNull(c, r)};
        if (cell.null) {
        } else if (types[c].kind == Kind::Double) {
          cell.real = std::bit_cast<double>(b.column(c)[r]);
        } else {
          cell.number = types[c].kind == Kind::Text ? rowOf(data, types[c], b.text(c, r)) : b.number(c, r);
        }
        row.push_back(cell);
      }
    }
  return table;
}

/// `want` is empty if a number is too large.
void compare(const CompiledPlan& plan, const TestData& data, std::span<const ParameterValue> parameters, std::span<const Type> types, const std::optional<Table>& want, bool ordered, WorkerPool& pool, const std::string& title) {
  const size_t before = memoryInUse();
  try {
    const Result result = plan.run(data.data(), parameters, pool);
    if (want) {
      Table got = tableOf(result, data, types);
      if (!ordered) std::ranges::stable_sort(got, [&](const auto& a, const auto& b) { return comesBefore(types, a, b); });
      std::string difference;
      if (got.size() != want->size()) difference = std::format("{} rows instead of {}", got.size(), want->size());
      for (size_t r = 0; difference.empty() && r < got.size(); ++r)
        for (size_t c = 0; c < types.size(); ++c)
          if (!isClose(types[c], got[r][c], (*want)[r][c])) difference = std::format("column {} of row {} is{} instead of{}", c, r, toString(got[r]), toString((*want)[r]));
      check(difference.empty(), std::format("{}: {}", title, difference));
    }
  } catch (const std::overflow_error&) {
    check(!want, std::format("{}: overflow", title));
  } catch (const std::runtime_error& e) { // some of the plans ask for huge tables
    check(std::string_view(e.what()).contains("too much memory"), std::format("{}: {}", title, e.what()));
  }
  check(memoryInUse() == before, std::format("{}: everything is given back", title));
}

/// If generated code crashes, it helps to know which plan it was.
volatile uint64_t currentPlan = 0;
extern "C" void onCrash(int signal) {
  std::array<char, 64> text{};
  const auto end = std::format_to_n(text.data(), text.size(), "typed plan {} crashed\n", uint64_t{currentPlan});
  (void)!::write(2, text.data(), static_cast<size_t>(end.size));
  std::signal(signal, SIG_DFL);
  std::raise(signal);
}

void testSeeds(WorkerPool& pool, std::span<const uint64_t> seeds, bool parameters) {
  const TestData usual({1500, 120, 25}, 5), empty({0, 3, 0}, 6), large({30'000, 200, 10}, 7), noPartners({300, 0, 1}, 8);
  Compiler compiler;
  if (seeds.size() == 1) compiler.onCompile = [](const char* table, const ir::Function& fn) { std::println(stderr, "{}:\n{}", table, fn.dump()); };
  for (int signal : {SIGSEGV, SIGBUS, SIGILL}) std::signal(signal, onCrash);
  setMemoryLimit(size_t{512} << 20);
  uint64_t found = 0, overflows = 0, refused = 0, skipped = 0;
  for (const uint64_t seed : seeds) {
    currentPlan = seed;
    const TestData& data = seed % 20 == 3 ? empty : seed % 20 == 7 ? noPartners : seed % 40 == 11 ? large : usual;
    Plan plan;
    RandomPlan random(plan, data, seed, parameters && seed % 2);
    const bool ordered = random.make();
    if (seeds.size() == 1) std::println(stderr, "{}", toString(plan));
    Interpreter interpreter(plan, data, random.patterns(), random.parameters());
    const std::vector<Type> types = interpreter.types();
    std::optional<Table> want;
    try {
      want = interpreter.run();
      found += want->size();
      for (auto& row : *want) // the rows of text are not in the result, so take the first one with the same text
        for (size_t c = 0; c < types.size(); ++c)
          if (types[c].kind == Kind::Text && !row[c].null) row[c].number = rowOf(data, types[c], interpreter.text(types[c], static_cast<uint64_t>(row[c].number)));
      if (!ordered) std::ranges::stable_sort(*want, [&](const auto& a, const auto& b) { return comesBefore(types, a, b); });
    } catch (const TooLarge&) {
      ++overflows;
    } catch (const TooManyRows&) {
      ++skipped;
      continue;
    }
    for (Strategy strategy : kStrategies) {
      const std::string title = std::format("typed plan {} with strategy {}", seed, name(strategy));
      try {
        const CompiledPlan compiled(compiler, plan, data.data(), strategy);
        for (WorkerPool* p : {&WorkerPool::serial(), &pool}) compare(compiled, data, random.parameters(), types, want, ordered, *p, std::format("{}, {} workers", title, p->size()));
      } catch (const ir::CompileError& e) {
        const std::string_view what = e.what();
        if (what.contains("the keys take more than 64 bits") || what.contains("too many values for a")) ++refused; // counts strategies; there is no way around this limit yet
        else check(false, std::format("{}: {}", title, e.what()));
      }
    }
  }
  setMemoryLimit(0);
  const uint64_t plans = seeds.size();
  check(plans < 100 || (found > plans * 10 && overflows < plans / 4 && refused < plans && skipped <= plans / 20), std::format("typed plans: {} rows, {} overflows, {} refused, {} skipped", found, overflows, refused, skipped));
}

} // namespace

void testTypedPlans(WorkerPool& pool) {
  std::vector<uint64_t> seeds(400);
  std::iota(seeds.begin(), seeds.end(), 0);
  // Each of these has found an error that the others do not find. They are of no use when the generator has changed.
  for (uint64_t seed : {40802, 41874, 54874, 55410, 59171, 62429, 68640, 71159, 82364, 98115, 106758, 158898, 169075, 216615, 238741}) seeds.push_back(seed);
  testSeeds(pool, seeds, false);
  testSeeds(pool, std::span(seeds).first(400), true);
  std::iota(seeds.begin(), seeds.end(), kNewer);
  testSeeds(pool, seeds, true);
}
void testTypedPlans(WorkerPool& pool, uint64_t first, uint64_t last) {
  std::vector<uint64_t> seeds(last - first);
  std::iota(seeds.begin(), seeds.end(), first);
  testSeeds(pool, seeds, true);
}
