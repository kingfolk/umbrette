#pragma once
// From the text of a query to code that runs.
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "sql/bound.h"
#include "sql/expectation.h"
#include "sql/parameters.h"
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
  std::optional<Strategy> strategy = {};  // else the planner chooses
  std::string* explanation = nullptr; // gets the plan

  // Values for the parameters. Then the code works only for these, as if they were in the text,
  const std::vector<Argument>* constants = nullptr;
  // or for all, but the planner takes them for what usually comes.
  const std::vector<Argument>* expected = nullptr;
  // The literals that values are compared with become parameters. The code still works only for these.
  bool hideLiterals = false;
  // The code also works for a table with half as many rows more.
  bool headroom = false;
};

/// Can run several times, also at once in several threads and with different parameters. Keeps the tables as they were
/// when it was made.
class CompiledSql {
public:
  /// Throws SqlError if the text is wrong or needs something that is not there yet.
  CompiledSql(Compiler& compiler, const Catalog& catalog, std::string_view text, const Options& options = {}, Timings* timings = nullptr);
  CompiledSql(CompiledSql&&) = default; // a copy would read the columns of this one

  /// Throws SqlError unless there is a suitable value for each parameter.
  Result run(std::span<const Argument> arguments, WorkerPool& pool = WorkerPool::serial()) const;
  Result run(WorkerPool& pool = WorkerPool::serial()) const { return run({}, pool); }

  /// The same code for the tables that are in the catalog now. Null if it could be wrong for them, and then `why` gets the
  /// reason; see PinnedTable::replacedBy. This one still has the old ones.
  std::shared_ptr<const CompiledSql> withTablesOf(const Catalog& catalog, std::string* why = nullptr) const;
  /// Which shares of the rows of its tables probably pass the conditions that depend on these parameters. Empty if that says
  /// nothing. Throws SqlError like `run`.
  std::vector<double> sharesFor(std::span<const Argument> arguments) const;
  /// Those for the values that the planner expected. Empty if it got none.
  const std::vector<double>& expectedShares() const { return code_->shares; }

  /// Whether the catalog still has these tables.
  bool isCurrent(const Catalog& catalog) const;

  /// Of the columns of the result.
  const std::vector<std::string>& names() const { return code_->names; }
  const plan::CompiledPlan& plan() const { return *code_->plan; }
  Strategy strategy() const { return code_->strategy; }
  /// How many values it needs to run.
  uint32_t parameters() const { return code_->parameters; }

private:
  /// What does not depend on the data, apart from what withTablesOf checks. Never changes.
  struct Code {
    std::vector<std::string> names;
    std::vector<uint64_t> maxRows; // of each table
    std::vector<std::shared_ptr<const void>> owners; // of dictionaries that are only here
    std::vector<Slot> slots;
    std::vector<Argument> literals;
    std::vector<Expectation> expectations;
    std::vector<double> shares;
    uint32_t parameters = 0;
    Strategy strategy = Strategy::ShortCircuit;
    std::optional<plan::CompiledPlan> plan;
  };
  CompiledSql() = default;
  const Dictionary* current(const Dictionary* names) const;
  static plan::ParameterValue valueOf(Slot slot, const Code& code, std::span<const Argument> arguments);
  void valuesOf(std::span<const Argument> arguments, std::pmr::vector<plan::ParameterValue>& values) const;

  std::shared_ptr<const Code> code_;
  std::vector<PinnedTable> tables_;
  std::vector<TableData> data_;
};

/// Something that is forced instead of what the planner would choose.
struct Way {
  const char* name;
  Options options;
};
/// Each strategy, and each choice of the planner made in another way.
std::span<const Way> allWays();

/// The rows as text. Runs the query in all ways, both with one worker and with those of `pool`, and throws
/// std::runtime_error if the results differ. Only the order of the rows may.
Lines runInAllWays(Compiler& compiler, const Catalog& catalog, std::string_view text, WorkerPool& pool, const std::vector<Argument>& arguments = {});

} // namespace umb::sql
