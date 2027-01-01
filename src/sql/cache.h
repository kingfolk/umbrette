#pragma once
// Code of queries that have run before, so that the next time takes only a lookup.
//
// What the code was made for can change: somebody can put another table in the catalog. So whoever asks gets code that
// was checked against the tables that are there now. If the code works for them it is used again, else it is made again.
// The cache lives no longer than the process, so the CPU is always the one that the code was made for.
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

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
  };
  struct Statistics {
    uint64_t hits = 0, rebound = 0, misses = 0, stale = 0; // each call counts once, unless the query is wrong
    uint64_t evictions = 0;
    size_t queries = 0, codeBytes = 0; // now
  };

  explicit QueryCache(const Catalog& catalog) : QueryCache(catalog, Limits()) {}
  QueryCache(const Catalog& catalog, Limits limits) : catalog_(catalog), limits_(limits) {}

  /// The query for the tables that are in the catalog now. Queries with the same text and options share the code, and
  /// with other `constants` they have other options. `expected` makes no difference, so the first ones count. If there
  /// already is code, neither `explanation` nor `notes` get anything. Throws SqlError like CompiledSql.
  std::shared_ptr<const CompiledSql> get(Compiler& compiler, std::string_view text, const Options& options = {}, Outcome* outcome = nullptr);

  /// Queries keep the tables that they have read until somebody asks for them again. This looks at all of them, and drops
  /// those whose code could be wrong for the tables of now.
  void refresh();
  void clear();
  Statistics statistics() const;

private:
  struct Entry {
    std::string key;
    std::shared_ptr<const CompiledSql> query;
    uint64_t changes; // of the catalog, when these were its tables
  };
  using Entries = std::list<Entry>;
  static void appendKey(std::pmr::string& key, std::string_view text, const Options& options);
  void drop(Entries::iterator entry);
  void shrink();

  const Catalog& catalog_;
  const Limits limits_;
  mutable std::mutex mutex_;
  Entries entries_; // the most recently used one is the first
  std::unordered_map<std::string_view, Entries::iterator> byKey_; // the keys are those of the entries
  Statistics statistics_;
};

} // namespace umb::sql
