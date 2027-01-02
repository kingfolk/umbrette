#include "sql/sql.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <memory_resource>
#include <optional>
#include <stdexcept>

namespace umb::sql {

CompiledSql::CompiledSql(Compiler& compiler, const Catalog& catalog, std::string_view text, const Options& options, Timings* timings) {
  std::array<std::byte, 1 << 15> buffer; // enough for most queries
  std::pmr::monotonic_buffer_resource arena(buffer.data(), buffer.size());
  using Clock = std::chrono::steady_clock;
  auto before = timings ? Clock::now() : Clock::time_point();
  const auto lap = [&](uint64_t Timings::*step) {
    if (!timings) return;
    const auto now = Clock::now();
    timings->*step = static_cast<uint64_t>(std::chrono::nanoseconds(now - before).count());
    before = now;
  };

  const ast::Select* select = parseQuery(text, &arena);
  lap(&Timings::parse);
  Query query(&arena);
  const auto code = std::make_shared<Code>();
  bind(query, text, select, catalog, {.constants = options.constants, .literals = options.hideLiterals ? &code->literals : nullptr});
  if (options.expected)
    for (const Slot& s : query.slots) query.expected.push_back(valueOf(s, *code, *options.expected));
  lap(&Timings::bind);
  plan::Plan plan(&arena);
  code->strategy = planQuery(query, options.planner, plan);
  if (options.strategy) code->strategy = *options.strategy;
  lap(&Timings::plan);
  if (options.explanation) *options.explanation = plan::toString(plan);
  if (options.headroom) code->expectations = Expectation::of(query); // without that, nobody asks for them
  if (options.expected)
    for (const Expectation& e : code->expectations) code->shares.push_back(e.share(query.expected));

  tables_.reserve(query.tables.size()), data_.reserve(query.tables.size());
  for (PinnedTable& t : query.tables) tables_.push_back(std::move(t));
  for (const PinnedTable& t : tables_) {
    data_.push_back(t.data());
    const uint64_t rows = t.table()->rows();
    code->maxRows.push_back(options.headroom ? std::min<uint64_t>(rows + rows / 2 + 1024, Row::kMax) : rows);
  }
  code->owners.assign(query.owners.begin(), query.owners.end());
  code->slots.assign(query.slots.begin(), query.slots.end());
  code->parameters = query.parameters;
  for (size_t i = 0; i < query.root->select.size(); ++i) code->names.emplace_back(query.root->names[i]);
  try {
    for (size_t i = 0; i < data_.size(); ++i) data_[i].rows = code->maxRows[i];
    code->plan.emplace(compiler, plan, data_, code->strategy);
    for (size_t i = 0; i < data_.size(); ++i) data_[i].rows = tables_[i].table()->rows();
  } catch (const ir::CompileError& e) {
    throw SqlError(std::string("this query is not supported: ") + e.what());
  }
  code_ = code;
  lap(&Timings::compile);
}

Result CompiledSql::run(std::span<const Argument> arguments, WorkerPool& pool) const {
  std::array<std::byte, 512> buffer;
  std::pmr::monotonic_buffer_resource arena(buffer.data(), buffer.size());
  std::pmr::vector<plan::ParameterValue> values(&arena);
  valuesOf(arguments, values);
  Result result = code_->plan->run(data_, values, pool);
  for (Type& t : result.types) {
    if (t.kind == Type::Kind::Count) t = typeOf<Dec<0>>();
    t.names = current(t.names);
  }
  result.owners = code_->owners;
  for (const PinnedTable& t : tables_) result.owners.push_back(t.table());
  return result;
}

void CompiledSql::valuesOf(std::span<const Argument> arguments, std::pmr::vector<plan::ParameterValue>& values) const {
  if (arguments.size() != code_->parameters) throw SqlError(std::format("the query needs {} values for its parameters and not {}", code_->parameters, arguments.size()));
  values.reserve(code_->slots.size());
  for (Slot slot : code_->slots) {
    slot.type.names = current(slot.type.names);
    values.push_back(valueOf(slot, *code_, arguments));
  }
}

std::vector<double> CompiledSql::sharesFor(std::span<const Argument> arguments) const {
  std::array<std::byte, 512> buffer;
  std::pmr::monotonic_buffer_resource arena(buffer.data(), buffer.size());
  std::pmr::vector<plan::ParameterValue> values(&arena);
  valuesOf(arguments, values);
  std::vector<double> shares;
  shares.reserve(code_->expectations.size());
  for (const Expectation& e : code_->expectations) shares.push_back(e.share(values));
  return shares;
}

plan::ParameterValue CompiledSql::valueOf(Slot slot, const Code& code, std::span<const Argument> arguments) {
  if (slot.parameter < kLiterals) return valueFor(slot, arguments);
  slot.parameter -= kLiterals;
  return valueFor(slot, code.literals);
}

const Dictionary* CompiledSql::current(const Dictionary* names) const {
  if (names)
    for (const PinnedTable& t : tables_)
      if (const Dictionary* other = t.current(names); other != names) return other;
  return names;
}

bool CompiledSql::isCurrent(const Catalog& catalog) const {
  return std::ranges::all_of(tables_, [&](const PinnedTable& t) { return catalog.find(t.table()->name()) == t.table(); });
}

std::shared_ptr<const CompiledSql> CompiledSql::withTablesOf(const Catalog& catalog, std::string* why) const {
  const std::shared_ptr<CompiledSql> other(new CompiledSql);
  other->code_ = code_;
  for (size_t i = 0; i < tables_.size(); ++i) {
    auto table = catalog.find(tables_[i].table()->name());
    auto replaced = table == tables_[i].table() ? std::optional(tables_[i]) : tables_[i].replacedBy(std::move(table), code_->maxRows[i], why);
    if (!replaced) return nullptr;
    other->tables_.push_back(std::move(*replaced));
  }
  for (const PinnedTable& t : other->tables_) other->data_.push_back(t.data());
  return other;
}

std::span<const Way> allWays() {
  static const auto ways = std::to_array<Way>({
      {"filters: one branch each", {.strategy = Strategy::ShortCircuit}},
      {"filters: one branch for all", {.strategy = Strategy::MergedBranch}},
      {"filters: no branch", {.strategy = Strategy::Branchless}},
      {"filters: vectors", {.strategy = Strategy::VectorFilter}},
      {"joins: as they are written", {.planner = {.searchOrder = false}}},
      {"joins: neighbors in a line", {.planner = {.mostPairs = 0}}},
      {"joins: no derived equalities", {.planner = {.deriveEqualities = false}}},
      {"joins: only hash tables", {.planner = {.direct = Use::Never}}},
      {"joins: direct tables", {.planner = {.direct = Use::IfPossible}}},
      {"joins: after all filters", {.planner = {.lateFilters = Use::Never}}},
      {"joins: before filters of columns", {.planner = {.lateFilters = Use::IfPossible}}},
      {"groups: none in arrays of workers", {.planner = {.arrays = false}}},
      {"groups: only hash tables", {.planner = {.arrays = false, .shared = Use::Never, .partition = Use::Never}}},
      {"groups: only hash tables, partitioned", {.planner = {.arrays = false, .shared = Use::Never, .partition = Use::IfPossible}}},
      {"groups: shared arrays", {.planner = {.arrays = false, .shared = Use::IfPossible, .own = Use::Never}}},
      {"groups: shared arrays, own sums", {.planner = {.arrays = false, .shared = Use::IfPossible, .own = Use::IfPossible}}},
      {"groups: never in a join", {.planner = {.fuse = false}}},
      {"groups: copied for joins", {.planner = {.lookUpGroups = false}}},
      {"groups: all of subqueries", {.planner = {.restrictGroups = Use::Never}}},
      {"groups: those that are looked for", {.planner = {.restrictGroups = Use::IfPossible}}},
      {"groups: in the last join if possible", {.planner = {.arrays = false, .orderToFuse = Use::IfPossible}}},
      {"groups: looked for after joins", {.planner = {.restrictEarly = Use::Never}}},
      {"groups: looked for before joins", {.planner = {.restrictGroups = Use::IfPossible, .restrictEarly = Use::IfPossible}}},
      {"groups: after outer joins", {.planner = {.groupEarly = false}}},
      {"reads: one for each subquery", {.planner = {.shareReads = false}}},
      {"literals: as parameters", {.hideLiterals = true}},
  });
  return ways;
}

Lines runInAllWays(Compiler& compiler, const Catalog& catalog, std::string_view text, WorkerPool& pool, const std::vector<Argument>& arguments) {
  std::optional<Lines> first, want; // as it came, and sorted
  const auto run = [&](const char* name, const CompiledSql& query, std::span<const Argument> values) {
    for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
      Lines got = printResult(query.run(values, *p), *p);
      if (!first) first = got;
      std::ranges::sort(got);
      if (!want) want = got;
      if (got != *want) throw std::runtime_error(std::format("{}, {} workers: there is another result for\n{}", name, p->size(), text));
    }
  };
  for (const Way& way : allWays()) run(way.name, CompiledSql(compiler, catalog, text, way.options), arguments);
  if (!arguments.empty()) {
    run("parameters: as constants", CompiledSql(compiler, catalog, text, {.constants = &arguments}), arguments);
    run("parameters: expected", CompiledSql(compiler, catalog, text, {.expected = &arguments}), arguments);
  }
  return *first;
}

} // namespace umb::sql
