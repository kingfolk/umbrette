#pragma once
// Decides how to compute a query: the order of its joins, which side of each is the hash table, and how it groups.
#include <string>
#include <vector>

#include "sql/bound.h"
#include "umb/plan.h"

namespace umb::sql {

/// What can be forced, to compare it with what the planner would do. The results are the same.
struct PlannerOptions {
  bool searchOrder = true; // of the joins; else as they are written
  bool fuse = true;        // a join and the GROUP BY of its key
  bool arrays = true;      // of groups, if there are few combinations of keys
  std::vector<std::string>* notes = nullptr; // gets a line for each decision
};

/// Makes the plan. Throws SqlError if there is no way to compute something.
void planQuery(Query& query, const PlannerOptions& options, plan::Plan& plan);

} // namespace umb::sql
