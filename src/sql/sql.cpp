#include "sql/sql.h"

#include <array>
#include <chrono>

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
  planQuery(query, options.planner, plan);
  lap(&Timings::plan);
  if (options.explanation) *options.explanation = plan::toString(plan);

  for (PinnedTable& t : query.tables) tables_.push_back(std::move(t));
  for (const PinnedTable& t : tables_) data_.push_back(t.data());
  owners_.assign(query.owners.begin(), query.owners.end());
  for (const PinnedTable& t : tables_) owners_.push_back(t.table());
  for (size_t i = 0; i < query.root->select.size(); ++i) names_.emplace_back(query.root->names[i]);
  try {
    plan_ = std::make_unique<plan::CompiledPlan>(compiler, plan, data_, options.strategy);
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

} // namespace umb::sql
