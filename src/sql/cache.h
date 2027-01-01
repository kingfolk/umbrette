#pragma once
// Code of queries that have run before, so that the next time takes only a lookup.
//
// What the code was made for can change: somebody can put another table in the catalog. So whoever asks gets code that
// was checked against the tables that are there now. If the code works for them it is used again, else it is made again.
// The cache lives no longer than the process, so the CPU is always the one that the code was made for.
//
// Code for parameters is right for all values, but its plan can be a bad one for most of them. So whoever gives the values
// gets code that was made for similar ones: with which not many more rows of a table pass, nor many less. A query has some
// plans then, which are made when they are needed.
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "sql/sql.h"

namespace umb::sql {

/// Can be used by several threads, each with a Compiler of its own.
class QueryCache {
public:
  /// The least recently used queries are dropped if there are more. Those that run at that moment finish.
  struct Limits {
    size_t queries = 1000;
    size_t codeBytes = size_t{16} << 20;
  };
  enum class Outcome : uint8_t {
    Hit,
    Rebound, // a table is another one, but the code works for it
    Miss,
    Stale,   // the code could be wrong for the tables that are there now, so it was made again
    Other,   // the code was made for values that are too different from the expected ones, so there is another one now
  };
  struct Statistics {
    uint64_t hits = 0, rebound = 0, misses = 0, stale = 0, others = 0; // each call counts once, unless the query is wrong
    uint64_t evictions = 0;
    size_t queries = 0, codeBytes = 0; // now. A query with two plans counts twice
  };

  explicit QueryCache(const Catalog& catalog) : QueryCache(catalog, Limits()) {}
  QueryCache(const Catalog& catalog, Limits limits) : catalog_(catalog), limits_(limits) {}

  /// The query for the tables that are in the catalog now. Queries with the same text and options share the code, and
  /// with other `constants` they have other options. With other `expected` values they share it as long as the planner
  /// would not expect kFar times as many rows of some table, or as few, and without any they get what was used last. If
  /// there already is code, neither `explanation` nor `notes` get anything. Throws SqlError like CompiledSql.
  std::shared_ptr<const CompiledSql> get(Compiler& compiler, std::string_view text, const Options& options = {}, Outcome* outcome = nullptr);

  /// Queries keep the tables that they have read until somebody asks for them again. This looks at all of them, and drops
  /// those whose code could be wrong for the tables of now.
  void refresh();
  void clear();
  Statistics statistics() const;

private:
  using Query = std::shared_ptr<const CompiledSql>;
  struct Plan {
    Query query;
    uint64_t changes; // of the catalog, when these were its tables
  };
  struct Entry {
    std::string key;
    std::vector<Plan> plans; // the most recently used one is the first. Never empty
  };
  using Entries = std::list<Entry>;
  static constexpr double kFar = 4;
  static constexpr double kFewest = 1e-3; // shares of a table that are less make no difference
  static constexpr size_t kPlans = 16;    // of a query. If these are not enough, the nearest one has to do
  static void appendKey(std::pmr::string& key, std::string_view text, const Options& options);
  /// How many times as many rows, or as few, for the table where this is the most.
  static double distance(std::span<const double> expected, const CompiledSql& query);
  Plan* find(std::string_view key, const CompiledSql* query);
  void drop(std::string_view key, const CompiledSql* query);
  void shrink();

  const Catalog& catalog_;
  const Limits limits_;
  mutable std::mutex mutex_;
  Entries entries_; // the most recently used one is the first
  std::unordered_map<std::string_view, Entries::iterator> byKey_; // the keys are those of the entries
  Statistics statistics_;
};

} // namespace umb::sql
