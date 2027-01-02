// Plans for people to read: every node on a line, with the nodes that it takes rows from below it.
#include <algorithm>
#include <array>
#include <bit>
#include <format>
#include <string>
#include <vector>

#include "umb/plan.h"

namespace umb::plan {
namespace {

template <class... F>
struct Overloaded : F... {
  using F::operator()...;
};

constexpr const char* kReadFirst = ", read before written";

class Writer {
public:
  explicit Writer(const Plan& plan) : plan_(plan) {}

  void node(NodeId id, int depth) {
    if (id.index >= plan_.nodes.size()) return line(depth, "nothing");
    if (depth > 200) return line(depth, "...");
    const auto inputs = std::visit(Overloaded{
        [&](const Scan& n) { return line(depth, std::format("scan table {}", n.table), id), std::array<NodeId, 2>{}; },
        [&](const Filter& n) { return line(depth, "filter " + exprs(n.predicates, " and "), id), std::array{n.input, NodeId{}}; },
        [&](const Project& n) { return line(depth, "project", id), std::array{n.input, NodeId{}}; },
        [&](const HashBuild& n) {
          constexpr std::array kDuplicates{"", ", with duplicates", ", without duplicates"};
          if (std::ranges::contains(tables_, id)) return line(depth, "the same table by " + exprs(n.keys)), std::array<NodeId, 2>{};
          tables_.push_back(id);
          return line(depth, (n.placement == Placement::Direct ? "direct table by " : "table by ") + exprs(n.keys) + kDuplicates[static_cast<size_t>(n.duplicates)] + (n.readFirst ? kReadFirst : ""), id), std::array{n.input, NodeId{}};
        },
        [&](const HashProbe& n) {
          constexpr std::array kJoins{"join", "semi join", "anti join", "outer join", "mark join"};
          return line(depth, std::format("{} on {}", kJoins[static_cast<size_t>(n.join)], exprs(n.keys)), id), std::array{n.build, n.input};
        },
        [&](const Aggregate& n) {
          constexpr std::array kGroupings{"group", "hash group", "partitioned group", "shared group", "local group"};
          return line(depth, n.keys.count ? std::format("{} by {}", kGroupings[static_cast<size_t>(n.grouping)], exprs(n.keys)) + (n.readFirst ? kReadFirst : "") : "aggregate", id), std::array{n.input, NodeId{}};
        },
        [&](const Collect& n) { return line(depth, "collect", id), std::array{n.input, NodeId{}}; },
        [&](const GroupJoin& n) { return line(depth, std::string("group join on ") + exprs(n.keys) + (n.own ? ", own sums" : "") + (n.readFirst ? kReadFirst : ""), id), std::array{n.build, n.input}; },
        [&](const TopK& n) {
          std::string text = n.limit == TopK::kAll ? "sort by " : std::format("first {} by ", n.limit);
          for (uint32_t i = 0; i < n.order.count; ++i) {
            const SortKey& k = plan_.sortKeys[n.order.first + i];
            text += std::format("{}{}{}{}", i ? ", " : "", name(k.column), k.descending ? " desc" : "", k.nullsFirst ? " nulls first" : "");
          }
          if (n.skip) text += std::format(", after {}", n.skip);
          return line(depth, text, id), std::array{n.input, NodeId{}};
        },
        [&](const Output& n) {
          std::string text = "output ";
          for (uint32_t i = 0; i < n.columns.count; ++i) text += (i ? ", " : "") + name(plan_.columnLists[n.columns.first + i]);
          return line(depth, text, id), std::array{n.input, NodeId{}};
        }}, plan_.nodes[id.index]);
    for (NodeId input : inputs)
      if (input.index != UINT32_MAX) node(input, depth + 1);
  }

  std::string expr(ExprId id) {
    if (id.index >= plan_.exprs.size()) return "?";
    return std::visit(Overloaded{
        [&](const Constant& c) { return constant(c); },
        [&](const ColumnRef& c) { return name(c.column); },
        [&](const Binary& b) {
          constexpr std::array kOps{"+", "-", "*", "/", "<", "<=", "=", "<>", "and", "or"};
          return std::format("({} {} {})", expr(b.a), kOps[static_cast<size_t>(b.op)], expr(b.b));
        },
        [&](const Unary& u) {
          switch (u.op) {
          case UnaryOp::Not: return "not " + expr(u.a);
          case UnaryOp::IsNull: return std::format("({} is null)", expr(u.a));
          case UnaryOp::ToDouble: return std::format("double({})", expr(u.a));
          case UnaryOp::Rescale: return std::format("rescale({}, {})", expr(u.a), u.amount);
          case UnaryOp::Year: return std::format("year({})", expr(u.a));
          case UnaryOp::Days: return std::format("days({})", expr(u.a));
          case UnaryOp::Floor: return std::format("floor({})", expr(u.a));
          case UnaryOp::Ceiling: return std::format("ceiling({})", expr(u.a));
          case UnaryOp::Round: return std::format("round({}, {})", expr(u.a), u.amount);
          }
          std::unreachable();
        },
        [&](const Case& c) { return std::format("case({}, {}, {})", expr(c.condition), expr(c.then), expr(c.otherwise)); },
        [&](const Mapped& m) {
          std::string values;
          for (uint32_t i = 0; i < std::min(m.bytes.count, 20u); ++i) values += std::format("{}{}", i ? " " : "", plan_.bytes[m.bytes.first + i]);
          return std::format("map({}, {}: {}{})", expr(m.value), m.first, values, m.bytes.count > 20 ? " ..." : "");
        },
        [&](const Translated& t) {
          std::string values;
          for (size_t i = 1; i < std::min<size_t>(t.by->numbers.size(), 9); ++i) values += std::format("{}{}", i > 1 ? " " : "", t.by->base + t.by->numbers[i]);
          return std::format("translated({}, {}: {}{})", expr(t.value), t.by->first, values, t.by->numbers.size() > 9 ? " ..." : "");
        },
        [&](const TextTest& t) {
          constexpr std::array kTests{"like", "<", "<="};
          return std::format("({} {} pattern {})", name(t.column), kTests[static_cast<size_t>(plan_.patterns[t.pattern].test)], t.pattern);
        },
        [&](const Parameter& p) { return std::format("${}", p.index + 1); },
        [&](const Scalar& s) { return std::format("scalar({})", name(s.column)); }}, plan_.exprs[id.index]);
  }

  std::string text;

private:
  static std::string constant(const Constant& c) {
    if (c.null) return "null";
    switch (c.type.kind) {
    case Type::Kind::Double: return std::format("{}", std::bit_cast<double>(c.raw[0]));
    case Type::Kind::String: return "'...'";
    case Type::Kind::Bool: return c.raw[0] ? "true" : "false";
    case Type::Kind::Enum: if (c.type.names && c.raw[0] < c.type.names->size) return std::format("'{}'", c.type.names->at(c.raw[0])); break;
    default: break;
    }
    const auto v = static_cast<int64_t>(c.raw[0]);
    return c.type.kind == Type::Kind::Decimal && c.type.scale ? std::format("{}e-{}", v, c.type.scale) : std::format("{}", v);
  }
  static std::string name(ColumnId id) { return std::format("#{}", id.index); }

  std::string exprs(List<ExprId> list, std::string_view between = ", ") {
    std::string result;
    for (uint32_t i = 0; i < list.count; ++i) result += std::format("{}{}", i ? between : "", expr(plan_.exprLists[list.first + i]));
    return result;
  }

  void line(int depth, std::string_view what, NodeId id = {}) {
    text += std::format("{:{}}{}", "", depth * 2, what);
    for (uint32_t i = 0; i < plan_.columns.size() && id.index != UINT32_MAX; ++i) {
      if (plan_.columns[i].node != id) continue;
      text += std::format("; #{} = {}", i, std::visit(Overloaded{
          [&](const TableColumn& c) { return std::format("column {}", c.index); },
          [&](const Computed& c) { return expr(c.value); },
          [&](const FromEntry& c) { return name(c.kept); },
          [&](const GroupKey& c) { return std::format("key {}", c.index); },
          [&](const Aggregated& a) {
            constexpr std::array kFunctions{"count", "count", "sum", "avg", "min", "max", "any"};
            return std::format("{}({})", kFunctions[static_cast<size_t>(a.function)], a.function == Function::CountRows ? "*" : expr(a.argument));
          },
          [&](const Found&) { return std::string("found"); }}, plan_.columns[i].value));
    }
    text += '\n';
  }

  const Plan& plan_;
  std::vector<NodeId> tables_; // that are in the text
};

} // namespace

std::string toString(const Plan& plan) {
  Writer w(plan);
  w.node(plan.output, 0);
  for (const Expr& e : plan.exprs) // what scalars stand for is not below the output
    if (const auto* s = std::get_if<Scalar>(&e); s && s->column.index < plan.columns.size()) {
      w.text += std::format("scalar(#{}):\n", s->column.index);
      w.node(plan.columns[s->column.index].node, 1);
    }
  return std::move(w.text);
}

} // namespace umb::plan
