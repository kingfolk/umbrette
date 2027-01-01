#pragma once
// Decides how to compute a query: the order of its joins, which side of each is the hash table, and how it groups.
#include <string>
#include <thread>
#include <vector>

#include "sql/bound.h"
#include "umb/codegen.h"
#include "umb/plan.h"

namespace umb::sql {

enum class Use : uint8_t { IfFaster, Never, IfPossible };
/// What can be forced, to compare it with what the planner would do. The results are the same.
struct PlannerOptions {
  // Joins.
  bool searchOrder = true;      // else as they are written
  uint32_t mostPairs = 500;     // of sets of relations that the search joins; if there are more, it joins neighbors in a line
  bool deriveEqualities = true; // a = c from a = b and b = c, for more orders
  Use direct = Use::IfFaster;   // tables with an entry for each possible key
  Use lateFilters = Use::IfFaster; // conditions that compare columns of a row, after its first join
  // Groups.
  bool arrays = true;         // one for each worker, if there are few combinations of keys
  Use shared = Use::IfFaster; // one array for all workers
  Use own = Use::IfFaster;    // instead of that, one of sums for each worker, which are added to it at the end
  Use partition = Use::IfFaster; // rows in a hash table by their key before anybody looks for their groups
  // Groups and joins.
  bool fuse = true;                   // a join and the GROUP BY of its key
  Use orderToFuse = Use::IfFaster;    // joins in an order that is slower, but ends with such a join
  bool lookUpGroups = true;           // look at groups where they are, without another table
  Use restrictGroups = Use::IfFaster; // of a subquery to those that somebody looks for
  Use restrictEarly = Use::IfFaster;  // and that before its other joins
  bool groupEarly = true;             // before an outer join, if each group has one row of the other side
  bool shareReads = true;             // one pass over a table for several subqueries, and one join for groups and their total

  unsigned workers = std::thread::hardware_concurrency(); // that will run it
  std::vector<std::string>* notes = nullptr;              // gets a line for each decision
};

/// Makes the plan, and says which strategy is the fastest for its filters. Throws SqlError if there is no way to compute
/// something.
Strategy planQuery(Query& query, const PlannerOptions& options, plan::Plan& plan);

} // namespace umb::sql
