#pragma once
// From the text of a query to code that runs.
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "sql/bound.h"
#include "sql/planner.h"
#include "umb/catalog.h"
#include "umb/compiled_plan.h"

namespace umb::sql {

/// How long each step took, in ns.
struct Timings {
  uint64_t parse = 0, bind = 0, plan = 0, compile = 0;
  uint64_t total() const { return parse + bind + plan + compile; }
};
struct Options {
  PlannerOptions planner = {};
  Strategy strategy = Strategy::VectorFilter;
  std::string* explanation = nullptr; // gets the plan
};

/// Can run several times, also at once in several threads. Keeps the tables as they were when it was made.
class CompiledSql {
public:
  /// Throws SqlError if the text is wrong or needs something that is not there yet.
  CompiledSql(Compiler& compiler, const Catalog& catalog, std::string_view text, const Options& options = {}, Timings* timings = nullptr);

  Result run(WorkerPool& pool = WorkerPool::serial()) const;
  /// Of the columns of the result.
  const std::vector<std::string>& names() const { return names_; }
  const plan::CompiledPlan& plan() const { return *plan_; }

private:
  std::vector<std::string> names_;
  std::vector<PinnedTable> tables_;
  std::vector<TableData> data_;
  std::vector<std::shared_ptr<const void>> owners_; // of dictionaries
  std::unique_ptr<plan::CompiledPlan> plan_;
};

/// The rows as text. Runs the query with each strategy and without each of the planner's choices, both with one worker and
/// with those of `pool`, and throws std::runtime_error if the results differ. Only the order of the rows may.
Lines runInAllWays(Compiler& compiler, const Catalog& catalog, std::string_view text, WorkerPool& pool);

} // namespace umb::sql
