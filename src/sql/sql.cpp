#include "sql/sql.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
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
  bind(query, text, select, catalog);
  lap(&Timings::bind);
  plan::Plan plan(&arena);
  strategy_ = planQuery(query, options.planner, plan);
  if (options.strategy) strategy_ = *options.strategy;
  lap(&Timings::plan);
  if (options.explanation) *options.explanation = plan::toString(plan);

  for (PinnedTable& t : query.tables) tables_.push_back(std::move(t));
  for (const PinnedTable& t : tables_) data_.push_back(t.data());
  owners_.assign(query.owners.begin(), query.owners.end());
  for (const PinnedTable& t : tables_) owners_.push_back(t.table());
  for (size_t i = 0; i < query.root->select.size(); ++i) names_.emplace_back(query.root->names[i]);
  try {
    plan_ = std::make_unique<plan::CompiledPlan>(compiler, plan, data_, strategy_);
  } catch (const ir::CompileError& e) {
    throw SqlError(std::string("this query is not supported: ") + e.what());
  }
  lap(&Timings::compile);
}

Result CompiledSql::run(WorkerPool& pool) const {
  Result result = plan_->run(data_, pool);
  for (Type& t : result.types)
    if (t.kind == Type::Kind::Count) t = typeOf<Dec<0>>();
  result.owners = owners_;
  return result;
}

std::span<const Way> allWays() {
  static const auto ways = std::to_array<Way>({
      {"filters: one branch each", {.strategy = Strategy::ShortCircuit}},
      {"filters: one branch for all", {.strategy = Strategy::MergedBranch}},
      {"filters: no branch", {.strategy = Strategy::Branchless}},
      {"filters: vectors", {.strategy = Strategy::VectorFilter}},
      {"joins: as they are written", {.planner = {.searchOrder = false}}},
      {"joins: no derived equalities", {.planner = {.deriveEqualities = false}}},
      {"joins: only hash tables", {.planner = {.direct = Use::Never}}},
      {"joins: direct tables", {.planner = {.direct = Use::IfPossible}}},
      {"groups: none in arrays of workers", {.planner = {.arrays = false}}},
      {"groups: only hash tables", {.planner = {.arrays = false, .shared = Use::Never}}},
      {"groups: shared arrays", {.planner = {.arrays = false, .shared = Use::IfPossible, .own = Use::Never}}},
      {"groups: shared arrays, own sums", {.planner = {.arrays = false, .shared = Use::IfPossible, .own = Use::IfPossible}}},
      {"groups: never in a join", {.planner = {.fuse = false}}},
      {"groups: copied for joins", {.planner = {.lookUpGroups = false}}},
      {"groups: all of subqueries", {.planner = {.restrictGroups = Use::Never}}},
      {"groups: those that are looked for", {.planner = {.restrictGroups = Use::IfPossible}}},
      {"groups: after outer joins", {.planner = {.groupEarly = false}}},
  });
  return ways;
}

Lines runInAllWays(Compiler& compiler, const Catalog& catalog, std::string_view text, WorkerPool& pool) {
  std::optional<Lines> first, want; // as it came, and sorted
  for (const Way& way : allWays()) {
    const CompiledSql query(compiler, catalog, text, way.options);
    for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
      Lines got = printResult(query.run(*p), *p);
      if (!first) first = got;
      std::ranges::sort(got);
      if (!want) want = got;
      if (got != *want) throw std::runtime_error(std::format("{}, {} workers: there is another result for\n{}", way.name, p->size(), text));
    }
  }
  return *first;
}

} // namespace umb::sql
